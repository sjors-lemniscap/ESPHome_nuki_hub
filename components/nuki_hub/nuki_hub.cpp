#include "nuki_hub.h"

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "esphome/core/version.h"
#include "esphome/components/network/util.h"
#ifdef USE_NUKI_HUB_API
#include "esphome/components/api/api_server.h"
#endif

#ifdef USE_MQTT
#include "esphome/components/mqtt/mqtt_client.h"
#endif
#ifdef USE_WIFI
#include "esphome/components/wifi/wifi_component.h"
#endif
#ifdef USE_LOGGER
#include "esphome/components/logger/logger.h"
#endif

#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"

#include <cmath>
#include <algorithm>
#include <cinttypes>
#include <cstring>
#include <memory>

namespace esphome::nuki_hub {


static const char *const TAG = "nuki_hub";

static const uint8_t RESTART_REASON_NONE = 0;
static const uint8_t RESTART_REASON_MQTT = 1;
static const uint8_t RESTART_REASON_BLUETOOTH = 2;

// Payloads this component writes to its own command topics, never commands
static bool is_placeholder(const std::string &payload) {
  return payload.empty() || payload == "--" || payload == "ack" || payload == "unknown_action" ||
         payload == "denied" || payload == "error";
}

static const char *esp_reset_reason_text() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "ESP_RST_POWERON: Reset due to power-on event.";
    case ESP_RST_EXT: return "ESP_RST_EXT: Reset by external pin.";
    case ESP_RST_SW: return "ESP_RST_SW: Software reset via esp_restart.";
    case ESP_RST_PANIC: return "ESP_RST_PANIC: Software reset due to exception/panic.";
    case ESP_RST_INT_WDT: return "ESP_RST_INT_WDT: Reset (software or hardware) due to interrupt watchdog";
    case ESP_RST_TASK_WDT: return "ESP_RST_TASK_WDT: Reset due to task watchdog.";
    case ESP_RST_WDT: return "ESP_RST_WDT: Reset due to other watchdogs.";
    case ESP_RST_DEEPSLEEP: return "ESP_RST_DEEPSLEEP: Reset after exiting deep sleep mode.";
    case ESP_RST_BROWNOUT: return "ESP_RST_BROWNOUT: Brownout reset (software or hardware)";
    case ESP_RST_SDIO: return "ESP_RST_SDIO: Reset over SDIO.";
    case ESP_RST_USB: return "ESP_RST_USB: Reset by USB peripheral.";
    case ESP_RST_JTAG: return "ESP_RST_JTAG: Reset by JTAG.";
    default: return "ESP_RST_UNKNOWN: Reset reason can not be determined.";
  }
}

const char *NukiHubComponent::result_to_string(CmdResult result) {
  switch (result) {
    case CmdResult::Success: return "success";
    case CmdResult::Failed: return "failed";
    case CmdResult::TimeOut: return "timeOut";
    case CmdResult::Working: return "working";
    case CmdResult::NotPaired: return "notPaired";
    case CmdResult::Lock_Busy: return "busy";
    case CmdResult::Error: return "error";
    default: return "undefined";
  }
}

// --------------------------------------------------------------------------------------------
// Setup
// --------------------------------------------------------------------------------------------

void NukiHubComponent::setup() {
  this->boot_millis_ = millis();
#ifdef USE_NUKI_HUB_API
  if (this->api_transport_) {
    this->attach_api_();
  }
#endif

  this->restart_reason_pref_ =
      global_preferences->make_preference<uint8_t>(fnv1_hash(this->topic_prefix_ + "_nuki_hub_restart"));
  uint8_t reason = RESTART_REASON_NONE;
  if (this->restart_reason_pref_.load(&reason) && reason != RESTART_REASON_NONE) {
    this->restart_reason_ = reason;
    uint8_t none = RESTART_REASON_NONE;
    this->restart_reason_pref_.save(&none);
  }

#ifdef USE_LOGGER
  if (this->mqtt_log_level_ > 0 && logger::global_logger != nullptr) {
    this->log_topic_ = this->hub_topic_("/maintenance/log");
    logger::global_logger->add_log_callback(
        this, [](void *self, uint8_t level, const char *tag, const char *message, size_t message_len) {
          static_cast<NukiHubComponent *>(self)->on_log_(level, message, message_len);
        });
  }
#endif

  if (this->log_marker_in_flash_) {
    this->log_marker_pref_ =
        global_preferences->make_preference<uint32_t>(fnv1_hash(this->topic_prefix_ + "_nuki_hub_log_marker"));
    uint32_t marker = 0;
    if (this->log_marker_pref_.load(&marker) && marker != 0) {
      this->log_marker_ = marker;
      this->log_marker_known_ = true;
    }
  }

  NukiBle *ble = this->ble();
  ble->set_debug_connect(this->debug_connect_);
  ble->set_debug_communication(this->debug_communication_);
  ble->set_debug_readable_data(this->debug_readable_data_);
  ble->set_debug_hex_data(this->debug_hex_data_);
  ble->set_debug_command(this->debug_command_);

  // The Bluetooth client is not registered as a component of its own, see loop()
  ble->setup();
  ble->set_event_handler(this);
  ble->initialize();
  ble->set_disconnect_timeout(this->ble_disconnect_timeout_);
  ble->set_challenge_prefetch(this->challenge_prefetch_);
  ble->set_fast_connection(this->fast_connection_);
  ble->set_general_timeout(this->ble_general_timeout_);
  ble->set_command_timeout(this->ble_command_timeout_);
  ble->set_action_timeout(this->ble_action_timeout_);

  if (!ble->is_paired_with_lock() && this->import_address_.size() == 6 && this->import_key_.size() == 32 &&
      this->import_auth_id_.size() == 4) {
    if (ble->import_credentials(this->import_address_.data(), this->import_key_.data(), this->import_auth_id_.data(),
                                this->security_pin_)) {
      ESP_LOGI(TAG, "Took over the pairing given in the configuration");
    } else {
      ESP_LOGE(TAG, "Could not store the pairing given in the configuration");
    }
  }

  // A PIN set while running (nuki_hub.set_security_pin) goes before the one of the configuration
  this->configured_pin_ = this->security_pin_;
  this->pin_override_pref_ =
      global_preferences->make_preference<uint32_t>(fnv1_hash(this->topic_prefix_ + "_nuki_hub_pin"));
  uint32_t override_pin = 0;
  if (this->pin_override_pref_.load(&override_pin) && override_pin != 0 && override_pin <= 999999) {
    ESP_LOGI(TAG, "Using the security PIN set while running, not the one of the configuration");
    this->security_pin_ = override_pin;
  }
  this->apply_security_pin_();

  this->register_handlers_();
  this->need_beacon_ = true;
  this->need_beacon_after_ = 0;
  this->setup_device();
  this->add_on_state_callback([this] { this->update_entities_(); });
  // Known from the start: nobody is ringing
  this->set_ring_entity_(false);

  if (ble->is_paired_with_lock()) {
    ESP_LOGI(TAG, "Paired with the Nuki %s", this->kind());
    this->want_state_ = true;
    this->want_config_ = true;
    this->want_battery_ = true;
    this->want_pin_check_ = this->security_pin_ != 0;
    this->want_keypad_ = true;
    this->want_fingerprints_ = true;
    this->want_auth_ = true;
    this->want_time_control_ = true;
    this->want_log_ = this->publish_auth_log_;
    this->want_time_ = this->update_time_;
  } else {
    ESP_LOGI(TAG, "Not paired with a Nuki %s yet, enable the pairing mode to pair", this->kind());
    ble->set_pairing_mode_active(this->pairing_mode_);
    this->arm_pairing_mode_timeout_();
  }

  if (this->interval_state_ > 0) {
    this->set_interval("state", this->interval_state_ * 1000, [this] {
      this->want_state_ = true;
      this->want_log_ = this->publish_auth_log_;
    });
  }
  if (this->interval_config_ > 0) {
    this->set_interval("config", this->interval_config_ * 1000, [this] {
      this->want_config_ = true;
      this->want_time_ = this->update_time_;
    });
  }
  if (this->interval_battery_ > 0) {
    this->set_interval("battery", this->interval_battery_ * 1000, [this] { this->want_battery_ = true; });
  }
  if (this->interval_keypad_ > 0) {
    // The fingerprints of a Keypad 2 are read together with the keypad codes
    this->set_interval("keypad", this->interval_keypad_ * 1000, [this] {
      this->want_keypad_ = true;
      this->want_fingerprints_ = true;
    });
  }
  if (this->interval_auth_ > 0) {
    this->set_interval("auth", this->interval_auth_ * 1000, [this] { this->want_auth_ = true; });
  }
  if (this->interval_time_control_ > 0) {
    this->set_interval("time_control", this->interval_time_control_ * 1000,
                       [this] { this->want_time_control_ = true; });
  }
}

void NukiHubComponent::dump_config() {
  ESP_LOGCONFIG(TAG, "Nuki Hub:");
  ESP_LOGCONFIG(TAG, "  Device: %s", this->kind());
  ESP_LOGCONFIG(TAG, "  Topic prefix: %s", this->topic_prefix_.c_str());
  ESP_LOGCONFIG(TAG, "  Paired: %s", YESNO(this->is_paired()));
  ESP_LOGCONFIG(TAG, "  Security PIN set: %s", YESNO(this->security_pin_ != 0));
  ESP_LOGCONFIG(TAG, "  Keypad control: %s", YESNO(this->keypad_control_));
  ESP_LOGCONFIG(TAG, "  Publish activity log: %s", YESNO(this->publish_auth_log_));
  ESP_LOGCONFIG(TAG, "  Command retries: %u, %" PRIu32 " ms apart", this->command_retries_, this->command_retry_delay_);
  ESP_LOGCONFIG(TAG, "  Query intervals: state %" PRIu32 " s, config %" PRIu32 " s, battery %" PRIu32 " s, keypad %" PRIu32
                     " s",
                this->interval_state_, this->interval_config_, this->interval_battery_, this->interval_keypad_);
}

// --------------------------------------------------------------------------------------------
// MQTT plumbing
// --------------------------------------------------------------------------------------------

std::string NukiHubComponent::topic_(const char *suffix) const {
  std::string topic = this->topic_prefix_;
  topic += '/';
  topic += this->kind();
  topic += suffix;
  return topic;
}

std::string NukiHubComponent::hub_topic_(const char *suffix) const { return this->topic_prefix_ + suffix; }

// Everything goes out through here. The MQTT client may refuse a message for the moment (with
// idf_send_async its queue holds 29): such a message waits in outbox_ and is sent from loop(),
// and so does everything after it, to keep the order. Log lines (qos 0) are not kept.
//
// Messages go out with QoS 0 unless mqtt_qos says otherwise. With QoS 1 the broker answers
// every message with an acknowledgement of its own, a small packet each, and the next command
// for the ESP32 waits behind those in the broker's connection until the ESP32 has acknowledged
// them, which it does up to a quarter of a second later: measured, 115 ms per command. What
// QoS 1 would add is a repeat after a lost connection, and everything is read and published
// again after one anyway.
bool NukiHubComponent::send_(const std::string &topic, const char *payload, size_t length, bool retain, uint8_t qos) {
#ifdef USE_MQTT
  if (mqtt::global_mqtt_client == nullptr) {
    return false;
  }
  if (!mqtt::global_mqtt_client->is_connected()) {
    // Clearing a retained topic is the one thing reading everything again after the
    // reconnect does not repeat: it waits for the broker
    return retain && length == 0 && this->keep_(topic, payload, 0, true);
  }
  if (this->outbox_.empty() &&
      mqtt::global_mqtt_client->publish(topic.c_str(), payload, length, qos == 0 ? 0 : this->publish_qos_, retain)) {
    return true;
  }
  return qos != 0 && this->keep_(topic, payload, length, retain);
#else
  return false;
#endif
}

// A waiting message is one block, the topic and the payload after it, in PSRAM where there
// is one: a keypad with 80 entries is 160 messages at once, more than the internal RAM has
// room for. Without PSRAM a small amount is kept and the rest is dropped and counted.
bool NukiHubComponent::keep_(const std::string &topic, const char *payload, size_t length, bool retain) {
  static const size_t limit = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0 ? 1024 * 1024 : 24 * 1024;
  const size_t size = topic.size() + 1 + length + 1;
  RAMAllocator<char> allocator;
  char *data = this->outbox_.size() < MAX_OUTBOX && this->outbox_bytes_ + size <= limit ? allocator.allocate(size) : nullptr;
  if (data == nullptr) {
    this->outbox_dropped_++;
    return false;
  }
  memcpy(data, topic.c_str(), topic.size() + 1);
  if (length > 0) {
    memcpy(data + topic.size() + 1, payload, length);
  }
  data[size - 1] = 0;
  this->outbox_.push_back({data, (uint32_t) topic.size(), (uint32_t) length, retain});
  this->outbox_bytes_ += size;
  return true;
}

void NukiHubComponent::drop_outgoing_(const Outgoing &message) {
  const size_t size = message.topic_length + 1 + message.length + 1;
  RAMAllocator<char> allocator;
  allocator.deallocate(message.data, size);
  this->outbox_bytes_ -= size;
}

void NukiHubComponent::flush_outbox_() {
#ifdef USE_MQTT
  if (this->outbox_.empty()) {
    return;
  }
  if (mqtt::global_mqtt_client == nullptr || !mqtt::global_mqtt_client->is_connected()) {
    // Published again from what is read after the reconnect, all but the topics to clear
    std::deque<Outgoing> kept;
    for (const auto &message : this->outbox_) {
      if (message.retain && message.length == 0) {
        kept.push_back(message);
      } else {
        this->drop_outgoing_(message);
      }
    }
    this->outbox_.swap(kept);
    return;
  }
  for (int i = 0; i < 8 && !this->outbox_.empty(); i++) {
    const Outgoing message = this->outbox_.front();
    if (!mqtt::global_mqtt_client->publish(message.data, message.data + message.topic_length + 1, message.length,
                                           this->publish_qos_, message.retain)) {
      break;
    }
    this->outbox_.pop_front();
    this->drop_outgoing_(message);
  }
  if (this->outbox_.empty() && this->outbox_dropped_ > 0) {
    ESP_LOGW(TAG, "%" PRIu32 " MQTT messages could not be kept for sending", this->outbox_dropped_);
    this->outbox_dropped_ = 0;
  }
#endif
}

// Nuki Hub's "MQTT logging": every log line as one message, without the colour codes of the
// serial log
void NukiHubComponent::on_log_(uint8_t level, const char *message, size_t length) {
  if (level > this->mqtt_log_level_ || this->in_log_) {
    return;
  }
  // ESPHome warns for every event while an API client is connected that did not ask for
  // them: not worth a message each
  if (this->api_transport_ && length > 20 && memmem(message, length, "esphome.nuki_hub' dropped", 25) != nullptr) {
    return;
  }
  this->in_log_ = true;
  char line[256];
  size_t n = 0;
  for (size_t i = 0; i < length && n < sizeof(line); i++) {
    if (message[i] == 0x1b) {
      while (i < length && message[i] != 'm') {
        i++;
      }
      continue;
    }
    if (message[i] == '\r' || message[i] == '\n') {
      continue;
    }
    line[n++] = message[i];
  }
  if (n > 0) {
    this->send_(this->log_topic_, line, n, false, 0);
  }
  this->in_log_ = false;
}

// Entities that follow a topic (topics: of the sensor, binary_sensor and text_sensor platforms)
void NukiHubComponent::update_topic_entities_(const char *suffix, const char *payload) {
  for (auto &listener : this->topic_listeners_) {
    if (listener.suffix == suffix) {
      listener.callback(payload);
    }
  }
#ifdef USE_TEXT_SENSOR
  for (auto &entity : this->topic_text_sensors_) {
    if (entity.first == suffix && entity.second->state != payload) {
      entity.second->publish_state(payload);
    }
  }
#endif
#ifdef USE_SENSOR
  for (auto &entity : this->topic_sensors_) {
    if (entity.first == suffix) {
      char *end = nullptr;
      const float value = strtof(payload, &end);
      if (end != payload && *end == 0) {
        entity.second->publish_state(value);
      }
    }
  }
#endif
#ifdef USE_BINARY_SENSOR
  for (auto &entity : this->topic_binary_sensors_) {
    if (entity.topic == suffix) {
      entity.sensor->publish_state(entity.payload_on == payload);
    }
  }
#endif
}

bool NukiHubComponent::setting_info(const std::string &key, DiscoverySetting &out) const {
  for (auto &setting : this->discovery_settings()) {
    if (key == setting.key) {
      out = setting;
      return true;
    }
  }
  for (auto &setting : this->extra_settings()) {
    if (key == setting.id()) {
      out = setting;
      return true;
    }
  }
  return false;
}

// Entities that follow one key of a JSON topic (topics: with key:)
static std::string json_text(JsonVariantConst value) {
  if (value.is<const char *>()) {
    return value.as<const char *>();
  }
  if (value.is<bool>()) {
    return value.as<bool>() ? "1" : "0";
  }
  std::string out;
  serializeJson(value, out);
  return out;
}

#ifdef USE_BINARY_SENSOR
void NukiHubComponent::add_json_binary_sensor(const std::string &topic, const std::string &key,
                                              const std::string &payload_on, binary_sensor::BinarySensor *s) {
  this->add_json_listener(topic, [key, payload_on, s](JsonObjectConst json) {
    JsonVariantConst value = json[key];
    if (!value.isNull()) {
      s->publish_state(json_text(value) == payload_on);
    }
  });
}
#endif
#ifdef USE_SENSOR
void NukiHubComponent::add_json_sensor(const std::string &topic, const std::string &key, sensor::Sensor *s) {
  this->add_json_listener(topic, [key, s](JsonObjectConst json) {
    JsonVariantConst value = json[key];
    if (value.is<float>()) {
      s->publish_state(value.as<float>());
    }
  });
}
#endif
#ifdef USE_TEXT_SENSOR
void NukiHubComponent::add_json_text_sensor(const std::string &topic, const std::string &key,
                                            text_sensor::TextSensor *s) {
  this->add_json_listener(topic, [key, s](JsonObjectConst json) {
    JsonVariantConst value = json[key];
    if (!value.isNull()) {
      const std::string text = json_text(value);
      if (s->state != text) {
        s->publish_state(text);
      }
    }
  });
}
#endif

// Everything a device publishes goes through here. The payload is not copied on the way, a
// keypad list can be tens of kilobytes and all of this lives in the internal RAM.
bool NukiHubComponent::publish_(const char *suffix, const char *payload, size_t length, bool retain) {
  this->update_topic_entities_(suffix, payload);
  if (this->raw_message_hook_) {
    this->raw_message_hook_(suffix, payload, length);
  }
  if (this->has_message_callbacks_) {
    this->message_callback_.call(std::string(suffix), std::string(payload, length));
  }
  return this->send_(this->topic_(suffix), payload, length, retain);
}

bool NukiHubComponent::publish_(const char *suffix, const std::string &payload, bool retain) {
  return this->publish_(suffix, payload.c_str(), payload.size(), retain);
}

bool NukiHubComponent::publish_(const char *suffix, const char *payload, bool retain) {
  return this->publish_(suffix, payload, strlen(payload), retain);
}

bool NukiHubComponent::publish_int_(const char *suffix, int64_t value, bool retain) {
  char buf[24];
  snprintf(buf, sizeof(buf), "%" PRId64, value);
  return this->publish_(suffix, buf, retain);
}

void NukiHubComponent::begin_config_verify_(std::shared_ptr<JsonDocument> result, const SettingTexts &expected) {
  this->finish_config_verify_();
  this->config_verify_expected_.clear();
  for (const auto &entry : expected) {
    // The two commands read back as 0 by design
    if (entry.first == "rebootNuki" || entry.first == "recalibrateNuki") {
      continue;
    }
    const char *outcome = (*result)[entry.first] | "";
    if (strcmp(outcome, "success") == 0) {
      this->config_verify_expected_.push_back(entry);
    }
  }
  this->config_verify_result_ = std::move(result);
  if (this->config_verify_expected_.empty()) {
    this->finish_config_verify_();
    return;
  }
  // Answered anyway when the configuration cannot be read
  this->set_timeout("config_verify", 20000, [this] { this->finish_config_verify_(); });
}

void NukiHubComponent::check_config_verify_(JsonObjectConst json) {
  for (auto it = this->config_verify_expected_.begin(); it != this->config_verify_expected_.end();) {
    JsonVariantConst value = json[it->first];
    if (value.isNull()) {
      ++it;
      continue;
    }
    const std::string read = util::as_text(value);
    if (!util::same_setting(it->second, read)) {
      ESP_LOGW(TAG, "Setting %s: the device answered success but has '%s', not '%s'", it->first.c_str(),
               read.c_str(), it->second.c_str());
      (*this->config_verify_result_)[it->first] = "notApplied";
    }
    it = this->config_verify_expected_.erase(it);
  }
}

void NukiHubComponent::finish_config_verify_() {
  if (!this->config_verify_result_) {
    return;
  }
  this->cancel_timeout("config_verify");
  JsonDocument &result = *this->config_verify_result_;
  bool changed = false;
  for (JsonPairConst pair : result.as<JsonObjectConst>()) {
    const char *outcome = pair.value() | "";
    changed = changed || (strcmp(pair.key().c_str(), "requestId") != 0 && strcmp(outcome, "success") == 0);
  }
  result["general"] = changed ? "success" : "noChange";
  this->publish_json_("/configuration/commandResult", result);
  this->config_verify_result_.reset();
  this->config_verify_expected_.clear();
}

bool NukiHubComponent::publish_json_(const char *suffix, JsonDocument &doc, bool retain) {
  if (this->config_verify_result_ && doc.is<JsonObjectConst>() &&
      (strcmp(suffix, "/configuration/basicJson") == 0 || strcmp(suffix, "/configuration/advancedJson") == 0)) {
    this->check_config_verify_(doc.as<JsonObjectConst>());
  }
  if (!this->json_listeners_.empty() && doc.is<JsonObjectConst>()) {
    for (auto &listener : this->json_listeners_) {
      if (listener.suffix == suffix) {
        listener.callback(doc.as<JsonObjectConst>());
      }
    }
  }
  // Written once into a buffer of the right size, in PSRAM where there is one. Without the
  // memory for it nothing is published: better than the abort a failed std::string would be.
  this->last_publish_too_large_ = false;
  const size_t length = measureJson(doc);
  // The MQTT client and the API each copy a message into the internal RAM to send it. A list
  // too large for what is free there is left out, the commands keep working without it.
  // (without PSRAM the text itself is a third copy there)
  static const bool psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0;
  if (length > 4096 && heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < (psram ? 2 : 3) * length + 24576) {
    ESP_LOGE(TAG, "%s is too large to publish (%u bytes, %u free)", suffix, (unsigned) length,
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    this->last_publish_too_large_ = true;
    return false;
  }
  RAMAllocator<char> allocator;
  char *buffer = allocator.allocate(length + 1);
  if (buffer == nullptr) {
    ESP_LOGE(TAG, "No memory for %s (%u bytes)", suffix, (unsigned) length);
    return false;
  }
  serializeJson(doc, buffer, length + 1);
  const bool sent = this->publish_(suffix, buffer, length, retain);
  allocator.deallocate(buffer, length + 1);
  return sent;
}

bool NukiHubComponent::publish_hub_(const char *suffix, const std::string &payload, bool retain) {
  return this->send_(this->hub_topic_(suffix), payload.c_str(), payload.size(), retain);
}

void NukiHubComponent::subscribe_(const char *suffix, std::function<void(const std::string &)> &&callback) {
  // Whoever sent one command often sends another: the connection stays for it. The answers
  // the component writes on the same topics ("0", "--") are not commands.
  this->handlers_.push_back({suffix, false, [this, callback = std::move(callback)](const std::string &payload) {
                               if (!is_placeholder(payload) && payload != "0") {
                                 this->arm_linger_();
                               }
                               callback(payload);
                             }});
}

void NukiHubComponent::arm_linger_() {
  if (this->connection_linger_ == 0) {
    return;
  }
  this->linger_active_ = true;
  this->client_work_ = true;
  this->linger_until_ = millis() + this->connection_linger_;
}

void NukiHubComponent::subscribe_hub_(const char *suffix, std::function<void(const std::string &)> &&callback) {
  this->handlers_.push_back({suffix, true, std::move(callback)});
}

// Everything the component can be told, by MQTT message or by the nuki_hub.command action
void NukiHubComponent::register_handlers_() {

  this->subscribe_("/action", [this](const std::string &payload) {
    if (is_placeholder(payload)) {
      return;
    }
    ESP_LOGI(TAG, "%s action received: %s", this->kind(), payload.c_str());
    // The plain action name of Nuki Hub, or {"action": "...", "requestId": "..."}
    std::string action = payload;
    std::string request_id;
    uint8_t timeout = 0;
    if (payload[0] == '{') {
      JsonDocument json(json_memory());
      if (deserializeJson(json, payload) || !json["action"].is<const char *>()) {
        this->publish_("/action", "unknown_action");
        return;
      }
      action = json["action"].as<const char *>();
      request_id = util::as_text(json["requestId"]);
      timeout = json["timeout"].as<unsigned int>();
      if (json["force"].is<JsonVariantConst>() || json["autoUnlock"].is<JsonVariantConst>() ||
          json["nameSuffix"].is<JsonVariantConst>()) {
        this->set_action_options(json["force"].as<bool>(), json["autoUnlock"].as<bool>(),
                                 util::as_text(json["nameSuffix"]));
      }
    }
    if (!this->is_paired()) {
      this->publish_("/action", "denied");
      this->publish_("/commandResult", "notPaired");
      this->publish_result_("/actionResult", request_id, action, "notPaired", false, millis());
      return;
    }
    if (this->queue_action(action, request_id, timeout)) {
      this->publish_("/action", "ack");
    } else {
      this->publish_("/action", "unknown_action");
      this->publish_result_("/actionResult", request_id, action, "unknown_action", false, millis());
    }
  });

  auto query = [this](const char *suffix, bool *flag, bool *with = nullptr) {
    this->subscribe_(suffix, [this, suffix, flag, with](const std::string &payload) {
      if (payload != "1") {
        return;
      }
      *flag = true;
      if (with != nullptr) {
        *with = true;
      }
      this->publish_(suffix, "0");
    });
  };
  query("/query/lockstate", &this->want_state_);
  query("/query/config", &this->want_config_);
  query("/query/battery", &this->want_battery_);
  query("/query/keypad", &this->want_keypad_, &this->want_fingerprints_);
  query("/query/authorizations", &this->want_auth_);
  query("/query/timecontrol", &this->want_time_control_);
  query("/query/fingerprints", &this->want_fingerprints_);

  this->subscribe_("/keypad/actionJson", [this](const std::string &payload) {
    if (is_placeholder(payload)) {
      return;
    }
    this->handle_keypad_action_(payload);
  });
  // {"from": 100, "to": 120, "requestId": "..."}: log entries by index, on logRange
  // Seconds to keep the connection open from now, 0 lets go of it
  this->subscribe_("/connection/hold", [this](const std::string &payload) {
    char *end = nullptr;
    const long seconds = strtol(payload.c_str(), &end, 10);
    if (end == payload.c_str() || seconds < 0) {
      return;
    }
    if (seconds == 0) {
      this->hold_active_ = false;
      this->linger_active_ = false;
      return;
    }
    this->hold_active_ = true;
    this->hold_until_ = millis() + (uint32_t) std::min<long>(seconds, 3600) * 1000;
    this->last_keep_alive_ = millis() - 10000;
  });
  this->subscribe_("/query/logRange", [this](const std::string &payload) {
    if (is_placeholder(payload) || payload == "0") {
      return;
    }
    const std::string request_id = util::request_id(payload);
    JsonDocument json(json_memory());
    const bool valid = !deserializeJson(json, payload) && json["from"].is<unsigned int>();
    const uint32_t from = valid ? json["from"].as<unsigned int>() : 0;
    const uint32_t to = valid && json["to"].is<unsigned int>() ? json["to"].as<unsigned int>() : from;
    const char *refusal = nullptr;
    if (!valid || from == 0 || to < from) {
      refusal = "invalidRange";
    } else if (to - from >= 100) {
      refusal = "rangeTooLarge";
    } else if (!this->is_paired()) {
      refusal = "notPaired";
    } else if (!this->pin_valid_) {
      refusal = "noValidPinSet";
    }
    if (refusal != nullptr) {
      this->publish_result_("/logRange", request_id, "", refusal, false, millis());
      return;
    }
    this->queue_log_range(from, to, request_id);
  });
  this->subscribe_("/keypad/configAction", [this](const std::string &payload) {
    if (is_placeholder(payload)) {
      return;
    }
    this->handle_keypad_config_action_(payload);
  });
  this->subscribe_("/keypad/fingerprintAction", [this](const std::string &payload) {
    if (is_placeholder(payload)) {
      return;
    }
    this->handle_fingerprint_action_(payload);
  });
  this->subscribe_("/logEnabledAction", [this](const std::string &payload) {
    if (is_placeholder(payload)) {
      return;
    }
    this->handle_log_enabled_action_(payload);
  });
  this->subscribe_("/keypad/batchJson", [this](const std::string &payload) {
    if (is_placeholder(payload)) {
      return;
    }
    this->handle_keypad_batch_(payload);
  });
  this->subscribe_("/keypad/syncJson", [this](const std::string &payload) {
    if (is_placeholder(payload)) {
      return;
    }
    this->handle_keypad_sync_(payload);
  });
  this->subscribe_("/authorization/action", [this](const std::string &payload) {
    if (is_placeholder(payload)) {
      return;
    }
    this->handle_auth_action_(payload);
  });
  this->subscribe_("/timecontrol/action", [this](const std::string &payload) {
    if (is_placeholder(payload)) {
      return;
    }
    this->handle_time_control_action(payload);
  });
  this->subscribe_("/configuration/action", [this](const std::string &payload) {
    if (is_placeholder(payload)) {
      return;
    }
    this->handle_config_action(payload);
  });

  // The marker of the last published log entry survives a restart as a retained message
  this->subscribe_("/lastRollingLog", [this](const std::string &payload) {
    if (this->log_marker_known_ || this->log_marker_in_flash_ || !util::is_number(payload)) {
      return;
    }
    this->log_marker_ = strtoul(payload.c_str(), nullptr, 10);
    this->log_marker_known_ = true;
    ESP_LOGD(TAG, "Last published log entry: %" PRIu32, this->log_marker_);
  });

#ifdef USE_MQTT
  // After a move from Nuki Hub its entities stay in Home Assistant next to the ones announced
  // here, as their retained discovery topics stay on the broker: this clears those of this
  // Nuki device
  this->subscribe_hub_("/maintenance/removeNukiHubDiscovery", [this](const std::string &payload) {
    if (payload != "1" || this->discovery_prefix_.empty() || this->discovery_nuki_id_ == 0 ||
        mqtt::global_mqtt_client == nullptr) {
      return;
    }
    char id[12];
    snprintf(id, sizeof(id), "%08" PRIx32, this->discovery_nuki_id_);
    const std::string scan_topic = this->discovery_prefix_ + "/+/" + id + "/+/config";
    auto removed = std::make_shared<uint16_t>(0);
    mqtt::global_mqtt_client->subscribe(
        scan_topic,
        [this, removed](const std::string &topic, const std::string &payload) {
          if (!payload.empty()) {
            (*removed)++;
            this->send_(topic, "", 0, true);
          }
        },
        1);
    this->set_timeout("nuki_hub_discovery", 10000, [this, scan_topic, removed] {
      mqtt::global_mqtt_client->unsubscribe(scan_topic);
      ESP_LOGI(TAG, "Removed %u Home Assistant discovery topics of Nuki Hub", *removed);
      this->publish_hub_("/maintenance/removeNukiHubDiscovery", to_string(*removed), false);
    });
  });
#endif
  this->subscribe_hub_("/maintenance/reset", [this](const std::string &payload) {
    if (payload != "1") {
      return;
    }
    ESP_LOGI(TAG, "Restart requested via MQTT");
    this->publish_hub_("/maintenance/reset", "0");
    // A clean disconnect sends no last will: say it here
    if (this->maintenance_enabled_) {
      this->publish_hub_("/maintenance/mqttConnectionState", "offline");
    }
    uint8_t reason = RESTART_REASON_MQTT;
    this->restart_reason_pref_.save(&reason);
    global_preferences->sync();
    this->set_timeout("restart", 500, [] { App.safe_reboot(); });
  });
  this->register_device_handlers();
}

// A restart that was asked for (the reset topic, a firmware update, ESPHome's own reasons):
// commands that will not be executed anymore get an answer instead of silence
void NukiHubComponent::on_shutdown() {
  this->interrupted_ = true;
  std::deque<Operation> dropped;
  dropped.swap(this->queue_);
  if (this->op_active_ && this->op_.done) {
    dropped.push_front(std::move(this->op_));
  }
  this->op_ = Operation{};
  this->op_active_ = false;
  for (auto &op : dropped) {
    if (op.done) {
      op.done(CmdResult::Error);
    }
  }
  this->flush_outbox_();
}

bool NukiHubComponent::command(const std::string &topic, const std::string &payload) {
  for (const auto &handler : this->handlers_) {
    if (!handler.hub && handler.suffix == topic) {
      handler.callback(payload);
      return true;
    }
  }
  ESP_LOGW(TAG, "No command topic '%s'", topic.c_str());
  return false;
}

void NukiHubComponent::on_mqtt_connected_() {
#ifdef USE_MQTT
  if (!this->subscribed_) {
    this->subscribed_ = true;
    for (const auto &handler : this->handlers_) {
      if (!this->mqtt_commands_) {
        // The broker only gets to read: commands come over the API
        break;
      }
      const auto *callback = &handler.callback;
      mqtt::global_mqtt_client->subscribe(
          handler.hub ? this->hub_topic_(handler.suffix.c_str()) : this->topic_(handler.suffix.c_str()),
          [callback](const std::string &topic, const std::string &payload) { (*callback)(payload); }, 1);
    }
    if (this->keypad_topic_per_entry_) {
      // Entry topics retained from before a restart: those of entries deleted since must go too
      mqtt::global_mqtt_client->subscribe(
          this->topic_("/keypad/codes/+"),
          [this](const std::string &topic, const std::string &payload) {
            const std::string id = topic.substr(topic.rfind('/') + 1);
            if (payload.empty() || !util::is_number(id) || id.size() > 5) {
              return;
            }
            const uint16_t code_id = strtoul(id.c_str(), nullptr, 10);
            if (std::find(this->keypad_published_ids_.begin(), this->keypad_published_ids_.end(), code_id) ==
                this->keypad_published_ids_.end()) {
              this->keypad_published_ids_.push_back(code_id);
            }
          },
          1);
    }
  }

  this->log_marker_deadline_ = millis() + 3000;
  this->discovery_published_ = false;
  this->discovery_pending_ = false;
  this->discovery_cursor_ = 0;
  this->keypad_published_hashes_.clear();
  this->auth_switches_.hashes.clear();
  this->time_control_switches_.hashes.clear();

  // What was read before the broker was there, or while it was away, was not published:
  // read everything again
  this->mqtt_connects_++;
  if (this->is_paired()) {
    this->want_state_ = this->want_config_ = this->want_battery_ = true;
    this->want_keypad_ = this->want_auth_ = this->want_time_control_ = true;
    this->want_fingerprints_ = true;
    this->want_log_ = this->publish_auth_log_;
  }

  this->publish_("/action", "--");
  this->publish_("/keypad/actionJson", "--");
  this->publish_("/keypad/commandResultJson", "--");
  this->publish_("/keypad/configAction", "--");
  this->publish_("/keypad/fingerprintAction", "--");
  this->publish_("/timecontrol/action", "--");
  this->publish_("/authorization/action", "--");
  this->publish_("/configuration/action", "--");
  this->publish_("/logEnabledAction", "--");
  this->reset_device_command_topics();
  this->publish_("/query/lockstate", "0");
  this->publish_("/query/config", "0");
  this->publish_("/query/battery", "0");
  this->publish_("/query/keypad", "0");
  this->publish_hub_("/maintenance/reset", "0");
  this->availability_published_ = false;
  this->set_available_(this->available_);

  char address[18] = {0};
  if (this->is_paired()) {
    this->ble()->get_mac_address(address);
    this->publish_("/address", address);
  }
  this->publish_maintenance_(true);
#endif
}

void NukiHubComponent::publish_maintenance_(bool initial) {
  if (!this->maintenance_enabled_) {
    return;
  }
  char buf[32];
  if (initial) {
    this->publish_hub_("/maintenance/mqttConnectionState", "online");
    this->publish_hub_("/maintenance/restartReasonNukiHub",
                       this->restart_reason_ == RESTART_REASON_MQTT
                           ? "RequestedViaMqtt"
                           : (this->restart_reason_ == RESTART_REASON_BLUETOOTH ? "BluetoothWatchdog" : "NotApplicable"));
    this->publish_hub_("/maintenance/restartReasonNukiEsp", esp_reset_reason_text());
    this->publish_hub_("/info/nukiHubVersion", std::string("esphome-") + NUKI_HUB_VERSION);
    this->publish_hub_("/info/nukiHubBuild", ESPHOME_VERSION);
    for (const auto &ip : network::get_ip_addresses()) {
      if (ip.is_set()) {
        char ip_buf[network::IP_ADDRESS_BUFFER_SIZE];
        this->publish_hub_("/info/nukiHubIp", ip.str_to(ip_buf));
        break;
      }
    }
#ifdef USE_WIFI
    this->publish_hub_("/maintenance/networkDevice", "Built-in Wi-Fi");
#else
    this->publish_hub_("/maintenance/networkDevice", "Ethernet");
#endif
  }
  snprintf(buf, sizeof(buf), "%" PRIu32, (uint32_t) ((millis() - this->boot_millis_) / 60000));
  this->publish_hub_("/maintenance/uptime", buf);
  snprintf(buf, sizeof(buf), "%" PRIu32, (uint32_t) esp_get_free_heap_size());
  this->publish_hub_("/maintenance/freeHeap", buf);
  // freeHeap includes external RAM (PSRAM) if the board has it, these two don't
  snprintf(buf, sizeof(buf), "%u", (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  this->publish_hub_("/maintenance/freeHeapInternal", buf);
  snprintf(buf, sizeof(buf), "%u", (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
  this->publish_hub_("/maintenance/minFreeHeapInternal", buf);
  this->publish_status_();
  {
    JsonDocument json(json_memory());
    json["commands"] = this->stat_commands_;
    json["failed"] = this->stat_failed_;
    json["retries"] = this->stat_retries_;
    json["averageMs"] = this->stat_commands_ ? this->stat_total_ms_ / this->stat_commands_ : 0;
    // What every exchange of a command is counted in; 0 while there is no connection
    json["connectionIntervalMs"] = this->ble()->get_connection_interval() * 1.25f;
    json["maxMs"] = this->stat_max_ms_;
    // Whether the next command finds the connection open, and whether it is kept open
    json["connected"] = this->ble()->connected();
    json["held"] = this->connection_held_();
    json["challengeAhead"] = this->ble()->challenge_prefetch_active();
    this->publish_json_("/bluetoothJson", json);
  }
#ifdef USE_WIFI
  if (wifi::global_wifi_component != nullptr) {
    snprintf(buf, sizeof(buf), "%d", wifi::global_wifi_component->wifi_rssi());
    this->publish_hub_("/maintenance/wifiRssi", buf);
  }
#endif
  if (this->is_paired()) {
    this->publish_int_("/rssi", this->ble()->get_rssi());
  }
}

// The Nuki device advertises about once a second. Without advertisements for minutes it is
// out of reach or without power, whatever the last command said.
void NukiHubComponent::check_beacon_age_() {
  if (!this->is_paired()) {
    return;
  }
  const int64_t last = this->ble()->get_last_received_beacon_ts();
  const int64_t now = esp_timer_get_time() / 1000;
  const bool silent = now - last > BEACON_TIMEOUT_MS && now > BEACON_TIMEOUT_MS;
  if (silent && !this->beacon_lost_) {
    this->beacon_lost_ = true;
    ESP_LOGW(TAG, "No Bluetooth advertisement from the %s for %u seconds", this->kind(),
             (unsigned) (BEACON_TIMEOUT_MS / 1000));
    this->set_available_(false);
  } else if (!silent && this->beacon_lost_) {
    this->beacon_lost_ = false;
    ESP_LOGI(TAG, "The %s is advertising again", this->kind());
    this->want_state_ = true;
  }
}

void NukiHubComponent::set_available_(bool available) {
  if (this->available_ == available && this->availability_published_) {
    return;
  }
  bool changed = this->available_ != available;
  this->available_ = available;
  this->availability_published_ = this->publish_("/availability", available ? "online" : "offline");
  if (changed) {
    if (!available) {
      this->publish_unavailable();
    }
    this->publish_status_();
    this->state_callback_.call();
  }
}

// Everything about the link to the Nuki device in one message
void NukiHubComponent::publish_status_() {
  JsonDocument json(json_memory());
  const bool paired = this->is_paired();
  json["paired"] = paired;
  json["available"] = this->available_;
  json["pinValid"] = this->pin_valid_;
  if (paired) {
    const int64_t last = this->ble()->get_last_received_beacon_ts();
    json["rssi"] = this->ble()->get_rssi();
    if (last > 0) {
      json["lastSeenSecondsAgo"] = (uint32_t) ((esp_timer_get_time() / 1000 - last) / 1000);
    }
  }
  json["queued"] = this->queue_.size() + (this->op_active_ ? 1 : 0);
  json["consecutiveFailures"] = this->consecutive_failures_;
  this->publish_json_("/status", json);
}

const char *NukiHubComponent::error_name(uint8_t code) {
  switch (code) {
    case 0xFD: return "ERROR_BAD_CRC";
    case 0xFE: return "ERROR_BAD_LENGTH";
    case 0xFF: return "ERROR_UNKNOWN";
    case 0x10: return "P_ERROR_NOT_PAIRING";
    case 0x11: return "P_ERROR_BAD_AUTHENTICATOR";
    case 0x12: return "P_ERROR_BAD_PARAMETER";
    case 0x13: return "P_ERROR_MAX_USER";
    case 0x20: return "K_ERROR_NOT_AUTHORIZED";
    case 0x21: return "K_ERROR_BAD_PIN";
    case 0x22: return "K_ERROR_BAD_NONCE";
    case 0x23: return "K_ERROR_BAD_PARAMETER";
    case 0x24: return "K_ERROR_INVALID_AUTH_ID";
    case 0x25: return "K_ERROR_DISABLED";
    case 0x26: return "K_ERROR_REMOTE_NOT_ALLOWED";
    case 0x27: return "K_ERROR_TIME_NOT_ALLOWED";
    case 0x28: return "K_ERROR_TOO_MANY_PIN_ATTEMPTS";
    case 0x29: return "K_ERROR_TOO_MANY_ENTRIES";
    case 0x2A: return "K_ERROR_CODE_ALREADY_EXISTS";
    case 0x2B: return "K_ERROR_CODE_INVALID";
    case 0x2C: return "K_ERROR_CODE_INVALID_TIMEOUT_1";
    case 0x2D: return "K_ERROR_CODE_INVALID_TIMEOUT_2";
    case 0x2E: return "K_ERROR_CODE_INVALID_TIMEOUT_3";
    case 0x40: return "K_ERROR_AUTO_UNLOCK_TOO_RECENT";
    case 0x41: return "K_ERROR_POSITION_UNKNOWN";
    case 0x42: return "K_ERROR_MOTOR_BLOCKED";
    case 0x43: return "K_ERROR_CLUTCH_FAILURE";
    case 0x44: return "K_ERROR_MOTOR_TIMEOUT";
    case 0x45: return "K_ERROR_BUSY";
    case 0x46: return "K_ERROR_CANCELED";
    case 0x47: return "K_ERROR_NOT_CALIBRATED";
    case 0x48: return "K_ERROR_MOTOR_POSITION_LIMIT";
    case 0x49: return "K_ERROR_MOTOR_LOW_VOLTAGE";
    case 0x4A: return "K_ERROR_MOTOR_POWER_FAILURE";
    case 0x4B: return "K_ERROR_CLUTCH_POWER_FAILURE";
    case 0x4C: return "K_ERROR_VOLTAGE_TOO_LOW";
    case 0x4D: return "K_ERROR_FIRMWARE_UPDATE_NEEDED";
    default: return "unknown";
  }
}

void NukiHubComponent::publish_result_(const char *topic, const std::string &request_id, const std::string &action,
                                       const char *result, bool refused_by_device, uint32_t received_at,
                                       const std::function<void(JsonObject)> &extra) {
  JsonDocument doc(json_memory());
  JsonObject json = doc.to<JsonObject>();
  if (!request_id.empty()) {
    json["requestId"] = request_id;
  }
  if (!action.empty()) {
    json["action"] = action;
  }
  // What a restart cut off was not tried and failed, it was not done
  json["result"] = this->interrupted_ && strcmp(result, "error") == 0 ? "interrupted" : result;
  if (refused_by_device) {
    const uint8_t code = this->ble()->get_last_error_code();
    json["error"] = error_name(code);
    json["errorCode"] = code;
  }
  json["durationMs"] = millis() - received_at;
  if (extra) {
    extra(json);
  }
  this->publish_json_(topic, doc, false);
  // The same on one topic for all commands, for a log of who asked for what
  json["command"] = topic + 1;
  this->publish_json_("/audit", doc, false);
}

void NukiHubComponent::answer_command_(const char *base, const std::string &request_id, const std::string &action,
                                       const char *result, bool refused_by_device, uint32_t received_at) {
  std::string topic = base;
  this->publish_((topic + "/commandResult").c_str(), result);
  this->publish_result_((topic + "/result").c_str(), request_id, action, result, refused_by_device, received_at);
}

// --------------------------------------------------------------------------------------------
// Queue
// --------------------------------------------------------------------------------------------

void NukiHubComponent::enqueue(Operation op, bool front) {
  if (this->queue_.size() >= MAX_QUEUE) {
    ESP_LOGW(TAG, "Command queue full, dropping '%s'", op.name);
    if (op.done) {
      op.done(CmdResult::Lock_Busy);
    }
    return;
  }
  if (front) {
    this->queue_.push_front(std::move(op));
  } else {
    this->queue_.push_back(std::move(op));
  }
}

bool NukiHubComponent::start_next_operation_() {
  if (!this->queue_.empty()) {
    this->op_ = std::move(this->queue_.front());
    this->queue_.pop_front();
  } else if (this->want_pin_check_) {
    this->want_pin_check_ = false;
    this->op_ = this->make_pin_operation_();
  } else if (this->want_state_) {
    this->want_state_ = false;
    this->op_ = this->make_state_operation();
  } else if (this->want_config_) {
    this->want_config_ = false;
    // The settings of a Keypad 2 are read together with the configuration of the device
    this->want_keypad_config_ = true;
    // And what the device counts about itself
    this->want_general_statistics_ = true;
    this->want_daily_statistics_ = true;
    this->want_door_sensor_config_ = true;
    this->want_log_enabled_ = true;
    this->want_builtin_network_ = true;
    this->op_ = this->make_config_operation();
  } else if (this->want_time_) {
    this->want_time_ = false;
    this->op_ = this->make_time_operation_();
    if (!this->op_.step) {
      return false;
    }
  } else if (this->want_keypad_ && this->config_valid()) {
    this->want_keypad_ = false;
    if (!this->has_keypad() || !this->pin_valid_) {
      return false;
    }
    this->op_ = this->make_keypad_operation_();
  } else if (this->want_log_ && this->log_marker_ready_()) {
    this->want_log_ = false;
    if (!this->pin_valid_) {
      return false;
    }
    this->op_ = this->make_log_operation();
  } else if (this->want_battery_) {
    this->want_battery_ = false;
    // What the device heard from a Keypad 2 is read together with the battery report
    this->want_keypad_info_ = true;
    this->op_ = this->make_battery_operation();
  } else if (this->want_auth_) {
    this->want_auth_ = false;
    if (!this->pin_valid_) {
      return false;
    }
    this->op_ = this->make_auth_operation_();
  } else if (this->want_time_control_) {
    this->want_time_control_ = false;
    if (!this->pin_valid_) {
      return false;
    }
    this->op_ = this->make_time_control_operation();
  } else if (this->want_keypad_config_ && this->config_valid()) {
    this->want_keypad_config_ = false;
    if (!this->has_keypad()) {
      return false;
    }
    this->op_ = this->make_keypad_config_operation_();
  } else if (this->want_keypad_info_ && this->config_valid()) {
    this->want_keypad_info_ = false;
    if (!this->has_keypad() || !this->pin_valid_) {
      return false;
    }
    this->op_ = this->make_keypad_info_operation_();
  } else if (this->want_log_enabled_ && this->config_valid()) {
    this->want_log_enabled_ = false;
    if (!this->pin_valid_) {
      return false;
    }
    this->op_ = this->make_log_enabled_operation_();
  } else if (this->want_door_sensor_config_ && this->config_valid()) {
    this->want_door_sensor_config_ = false;
    this->op_ = this->make_door_sensor_config_operation();
    if (!this->op_.step) {
      return false;
    }
  } else if (this->want_general_statistics_ && this->config_valid()) {
    this->want_general_statistics_ = false;
    if (!this->pin_valid_) {
      return false;
    }
    this->op_ = this->make_general_statistics_operation();
    if (!this->op_.step) {
      return false;
    }
  } else if (this->want_daily_statistics_ && this->config_valid()) {
    this->want_daily_statistics_ = false;
    if (!this->pin_valid_) {
      return false;
    }
    this->op_ = this->make_daily_statistics_operation();
    if (!this->op_.step) {
      return false;
    }
  } else if (this->want_builtin_network_ && this->config_valid()) {
    this->want_builtin_network_ = false;
    if (!this->pin_valid_) {
      return false;
    }
    this->op_ = this->make_builtin_network_operation();
    if (!this->op_.step) {
      return false;
    }
  } else if (this->want_fingerprints_ && this->config_valid()) {
    this->want_fingerprints_ = false;
    if (!this->has_keypad() || !this->pin_valid_) {
      return false;
    }
    this->op_ = this->make_fingerprint_operation_();
  } else {
    return false;
  }
  this->op_active_ = true;
  this->op_retry_pending_ = false;
  this->op_started_ = millis();
  this->op_retries_left_ = this->op_.retry ? this->command_retries_ : 0;
  ESP_LOGD(TAG, "Starting: %s", this->op_.name);
  return true;
}

// It is the same radio for all devices on this ESP32: while one of them connects or is
// connected, none of them is heard advertising.
uint8_t NukiHubComponent::radio_users_ = 0;

// Whether to try to connect. After a connection could not be set up (and at the start), the
// device first has to be heard advertising again: an attempt takes the radio for ten seconds,
// from every device on this ESP32. If it stays silent while the radio listens, it is out of
// range or without power, and commands are answered at once instead of after all retries.
NukiHubComponent::Presence NukiHubComponent::presence_(uint32_t now) {
  const int64_t beacon = this->ble()->get_last_received_beacon_ts();
  const uint32_t elapsed = std::min<uint32_t>(now - this->presence_tick_, 1000);
  this->presence_tick_ = now;
  if (!this->need_beacon_) {
    return Presence::PRESENT;
  }
  if (beacon > this->need_beacon_after_) {
    this->need_beacon_ = false;
    this->silent_listen_ms_ = 0;
    return Presence::PRESENT;
  }
  if (radio_users_ == 0) {
    this->silent_listen_ms_ += elapsed;
  }
  return this->silent_listen_ms_ > SILENT_MS ? Presence::SILENT : Presence::WAITING;
}

void NukiHubComponent::require_beacon_() {
  this->need_beacon_ = true;
  this->need_beacon_after_ = esp_timer_get_time() / 1000;
  this->silent_listen_ms_ = 0;
}

void NukiHubComponent::end_attempt_() {
  if (this->attempt_started_ == 0) {
    return;
  }
  this->attempt_started_ = 0;
  if (radio_users_ > 0) {
    radio_users_--;
  }
}

void NukiHubComponent::finish_operation_(CmdResult result) {
  this->end_attempt_();
  // A refusal by the device (Failed) or missing pairing won't change by asking again
  const bool retryable = result != CmdResult::Success && result != CmdResult::Failed && result != CmdResult::NotPaired;

  if (result == CmdResult::Success) {
    this->consecutive_failures_ = 0;
    this->last_success_ = millis();
    this->set_available_(true);
  } else if (result != CmdResult::Failed && this->consecutive_failures_ < 255) {
    this->consecutive_failures_++;
  }

  if (retryable && this->op_retries_left_ > 0) {
    const uint8_t attempt = this->command_retries_ - this->op_retries_left_ + 1;
    this->op_retries_left_--;
    ESP_LOGW(TAG, "%s: Last command failed (%s), retrying after %" PRIu32 " milliseconds. Retry %u of %u", this->kind(),
             result_to_string(result), this->command_retry_delay_, attempt, this->command_retries_);
    this->publish_int_("/retry", attempt);
    this->stat_retries_++;
    this->op_retry_pending_ = true;
    this->next_op_time_ = millis() + this->command_retry_delay_;
    return;
  }

  if (result != CmdResult::Success) {
    ESP_LOGD(TAG, "%s: %s", this->op_.name, result_to_string(result));
    if (this->consecutive_failures_ >= 5) {
      this->set_available_(false);
    }
  } else {
    ESP_LOGD(TAG, "%s: success (%u ms, started %u ms after the one before ended)", this->op_.name,
             (unsigned) (millis() - this->op_started_), (unsigned) (this->op_started_ - this->last_op_end_));
  }
  if (this->op_retries_left_ != this->command_retries_ && this->op_.retry) {
    this->publish_int_("/retry", 0);
  }

  const uint32_t took = millis() - this->op_started_;
  this->stat_commands_++;
  this->stat_total_ms_ += took;
  this->stat_max_ms_ = std::max(this->stat_max_ms_, took);
  if (retryable) {
    this->stat_failed_++;
  }

  this->last_op_end_ = millis();
  this->op_active_ = false;
  this->op_retry_pending_ = false;
  this->next_op_time_ = millis() + 5;
  std::function<void(CmdResult)> done = std::move(this->op_.done);
  this->op_ = Operation{};
  if (done) {
    done(result);
  }
  // The next command will want a challenge: ask for it while nothing else is going on
  this->ble()->prefetch_challenge();
  if (this->linger_active_ && this->client_work_) {
    // Counted from the end of what the client asked for, not from when it asked
    this->linger_until_ = millis() + this->connection_linger_;
  }
}

// Keeps the connection open while it is held: the device ends one that is silent for about
// ten seconds, so something small is exchanged every five. Costs the device battery.
void NukiHubComponent::service_connection_hold_(uint32_t now) {
  if (this->hold_active_ && (int32_t) (now - this->hold_until_) >= 0) {
    this->hold_active_ = false;
    this->publish_("/connection/hold", "0", false);
  }
  if (this->linger_active_ && (int32_t) (now - this->linger_until_) >= 0) {
    this->linger_active_ = false;
  }
  if (!this->op_active_ && this->queue_.empty() && this->keypad_commands_pending_ == 0) {
    // What follows by itself (the list read back later, the state after an action) does not
    // keep the connection any longer
    this->client_work_ = false;
  }
  if (!this->connection_held_()) {
    return;
  }
  NukiBle *ble = this->ble();
  if (!ble->is_paired_with_lock() || this->op_active_ || !this->queue_.empty()) {
    this->last_keep_alive_ = now;
    return;
  }
  if (ble->connected()) {
    ble->hold_connection();
    if (now - this->last_keep_alive_ >= 5000) {
      this->last_keep_alive_ = now;
      if (ble->challenge_prefetch_active()) {
        ble->prefetch_challenge(true);
      } else {
        this->want_state_ = true;
      }
    }
  } else if (now - this->last_keep_alive_ >= 10000) {
    // Reading the state opens the connection again
    this->last_keep_alive_ = now;
    this->want_state_ = true;
  }
}

void NukiHubComponent::loop() {
  NukiBle *ble = this->ble();
  // Drives the registration and the connection lifecycle of the Bluetooth client
  ble->loop();

  const uint32_t now = millis();
  const bool busy = this->op_active_ && !this->op_retry_pending_;
  // Every step of a command waits for an answer of the device. Looking for it often keeps
  // that wait short, so while a command runs the loop is asked to run without its usual pause.
  if (this->unpair_requested_) {
    this->do_unpair_();
  }
  // Running without pause keeps every lower priority task of the system from running, the
  // idle task that feeds the watchdog among them: a command that waits five seconds for the
  // device would end in a watchdog reset. So the loop takes its normal pause a few times a
  // second, which costs a command a few milliseconds.
  const bool want_fast = ble->is_paired_with_lock() && (busy || !this->queue_.empty());
  if (want_fast && now - this->high_frequency_since_ < 200) {
    this->high_frequency_.start();
  } else {
    this->high_frequency_.stop();
    this->high_frequency_since_ = now;
  }
  // With nothing to do a look ten times a second is enough; a command that arrived must not
  // wait for that
#ifdef USE_NUKI_HUB_API
  if (this->api_transport_) {
    this->flush_api_();
  }
#endif
  const bool active = busy || !this->queue_.empty() || this->keypad_commands_pending_ > 0;
  if (now - this->last_loop_ < (active ? 2 : 100)) {
    return;
  }
  this->last_loop_ = now;

#ifdef USE_MQTT
  const bool mqtt_connected = mqtt::global_mqtt_client != nullptr && mqtt::global_mqtt_client->is_connected();
  if (mqtt_connected && !this->mqtt_was_connected_) {
    this->on_mqtt_connected_();
  }
  this->mqtt_was_connected_ = mqtt_connected;
  if (mqtt_connected && now - this->last_maintenance_ >= 60000) {
    this->last_maintenance_ = now;
    this->publish_maintenance_(false);
  }
#endif
  this->flush_outbox_();
  this->service_connection_hold_(now);
  if (this->discovery_pending_ && now - this->discovery_at_ >= 150) {
    this->publish_discovery_(this->discovery_nuki_id_, this->discovery_device_name_, this->discovery_firmware_);
  }
  if (this->keypad_entries_more_ && now - this->keypad_entries_at_ >= 150) {
    this->publish_keypad_entries_();
  }
  if (now - this->last_beacon_check_ >= 10000) {
    this->last_beacon_check_ = now;
    this->check_beacon_age_();
    this->check_bluetooth_watchdog_(now);
  }

  ble->update_connection_state();

  if (!ble->is_paired_with_lock()) {
    if (this->pairing_mode_) {
      AuthorizationIdType type = this->pairing_as_app_ ? AuthorizationIdType::App : AuthorizationIdType::Bridge;
      if (ble->pair_nuki(type) == PairingResult::Success) {
        ESP_LOGI(TAG, "Paired with the Nuki %s", this->kind());
        this->need_beacon_ = false;
        this->set_pairing_mode(false);
        if (this->security_pin_ != 0) {
          if (ble->is_lock_ultra()) {
            ble->save_ultra_pincode(this->security_pin_);
          } else {
            ble->save_security_pincode((uint16_t) this->security_pin_);
          }
        }
        this->want_state_ = this->want_config_ = this->want_battery_ = true;
        this->want_keypad_ = this->want_auth_ = this->want_time_control_ = true;
        this->want_fingerprints_ = true;
        this->want_pin_check_ = this->security_pin_ != 0;
        this->want_log_ = this->publish_auth_log_;
        this->paired_callback_.call();
        char address[18] = {0};
        ble->get_mac_address(address);
        this->publish_("/address", address);
      }
    }
    return;
  }

  if (this->keypad_refresh_at_ != 0 && (int32_t) (now - this->keypad_refresh_at_) >= 0 &&
      this->keypad_commands_pending_ == 0) {
    this->keypad_refresh_at_ = 0;
    this->want_keypad_ = true;
  }
  if (this->log_refresh_at_ != 0 && (int32_t) (now - this->log_refresh_at_) >= 0) {
    this->log_refresh_at_ = 0;
    this->want_log_ = this->publish_auth_log_;
  }

  if (this->op_active_ && !this->op_retry_pending_) {
    CmdResult result = this->op_.step();
    if (result == CmdResult::Working) {
      result = this->check_attempt_deadline_(now);
    }
    if (result != CmdResult::Working) {
      this->finish_operation_(result);
    }
    return;
  }

  if ((int32_t) (now - this->next_op_time_) < 0) {
    return;
  }

  const Presence presence = this->presence_(now);
  if (presence == Presence::WAITING) {
    return;
  }
  if (presence == Presence::SILENT) {
    // What waits for an answer gets it now, the rest waits for the device to come back
    if (this->op_retry_pending_ || !this->queue_.empty()) {
      if (!this->op_retry_pending_) {
        this->op_ = std::move(this->queue_.front());
        this->queue_.pop_front();
        this->op_active_ = true;
        this->op_started_ = now;
      }
      this->op_retry_pending_ = false;
      this->op_retries_left_ = 0;
      if (!this->silent_logged_) {
        this->silent_logged_ = true;
        ESP_LOGW(TAG, "The %s is not advertising (out of range or without power), not trying to connect",
                 this->kind());
      }
      this->set_available_(false);
      this->finish_operation_(CmdResult::TimeOut);
    }
    return;
  }
  this->silent_logged_ = false;

  if (this->op_retry_pending_) {
    this->op_retry_pending_ = false;
  } else if (!this->start_next_operation_()) {
    return;
  }
  this->attempt_started_ = now == 0 ? 1 : now;
  radio_users_++;
  this->attempt_connected_ = false;
  CmdResult result = this->op_.step();
  if (result != CmdResult::Working) {
    this->finish_operation_(result);
  }
}

// The Bluetooth code waits for the connection without a limit of its own: a device that is
// out of reach, switched off or held by another peer would block the queue for good.
CmdResult NukiHubComponent::check_attempt_deadline_(uint32_t now) {
  NukiBle *ble = this->ble();
  if (!this->attempt_connected_ && ble->connected()) {
    this->attempt_connected_ = true;
  }
  const uint32_t elapsed = now - this->attempt_started_;
  if (!this->attempt_connected_ && elapsed > CONNECT_DEADLINE_MS) {
    ESP_LOGW(TAG, "%s: Send encr msg failed due to unable to connect", this->kind());
    ble->disconnect();
    ble->abort_command();
    this->require_beacon_();
    return CmdResult::TimeOut;
  }
  if (elapsed > ATTEMPT_DEADLINE_MS) {
    ESP_LOGW(TAG, "%s: '%s' did not finish within %u seconds", this->kind(), this->op_.name,
             (unsigned) (ATTEMPT_DEADLINE_MS / 1000));
    ble->disconnect();
    ble->abort_command();
    return CmdResult::TimeOut;
  }
  return CmdResult::Working;
}

void NukiHubComponent::notify(EventType event_type) {
  switch (event_type) {
    case EventType::KeyTurnerStatusUpdated:
      if (!this->status_flag_) {
        this->status_flag_ = true;
        ESP_LOGD(TAG, "The %s announces a state change", this->kind());
        this->publish_("/statusUpdated", "1");
        this->want_state_ = true;
        this->want_log_ = this->publish_auth_log_;
      }
      break;
    case EventType::KeyTurnerStatusReset:
      this->status_flag_ = false;
      this->publish_("/statusUpdated", "0");
      break;
    case EventType::ERROR_BAD_PIN:
      ESP_LOGW(TAG, "The %s refused the security PIN", this->kind());
      this->pin_valid_ = false;
      break;
    case EventType::BLE_ERROR_ON_DISCONNECT:
      ESP_LOGW(TAG, "Bluetooth connection ended unexpectedly");
      break;
  }
}

void NukiHubComponent::apply_security_pin_() {
  NukiBle *ble = this->ble();
  if (this->security_pin_ != 0) {
    if (ble->is_lock_ultra()) {
      ble->save_ultra_pincode(this->security_pin_, false);
    } else if (ble->get_security_pincode() != (uint16_t) this->security_pin_) {
      ble->save_security_pincode((uint16_t) this->security_pin_);
    }
  }
}

void NukiHubComponent::override_security_pin(uint32_t pin) {
  if (pin > 999999) {
    ESP_LOGW(TAG, "A security PIN has at most 6 digits");
    return;
  }
  this->pin_override_pref_.save(&pin);
  this->security_pin_ = pin != 0 ? pin : this->configured_pin_;
  ESP_LOGI(TAG, "Security PIN %s", pin != 0 ? "replaced" : "back to the one of the configuration");
  this->apply_security_pin_();
  this->pin_valid_ = false;
  this->pin_checked_ = false;
  this->want_pin_check_ = this->security_pin_ != 0 && this->is_paired();
  this->state_callback_.call();
}

void NukiHubComponent::arm_pairing_mode_timeout_() {
  if (!this->pairing_mode_ || this->pairing_mode_timeout_ == 0) {
    this->cancel_timeout("pairing_mode");
    return;
  }
  this->set_timeout("pairing_mode", this->pairing_mode_timeout_, [this] {
    if (this->pairing_mode_) {
      ESP_LOGW(TAG, "No Nuki %s was paired in time", this->kind());
      this->set_pairing_mode(false);
    }
  });
}

void NukiHubComponent::set_pairing_mode(bool enabled) {
  const bool changed = this->pairing_mode_ != enabled;
  this->pairing_mode_ = enabled;
  this->ble()->set_pairing_mode_active(enabled);
  ESP_LOGI(TAG, "Pairing mode %s", enabled ? "on" : "off");
  this->arm_pairing_mode_timeout_();
  this->state_callback_.call();
  if (changed) {
    this->pairing_mode_callback_.call(enabled);
  }
}

// Takes effect in loop(): it may be asked for from within a running command (an automation
// reacting to something that command published).
void NukiHubComponent::unpair() { this->unpair_requested_ = true; }

void NukiHubComponent::do_unpair_() {
  this->unpair_requested_ = false;
  this->ble()->disconnect();
  this->ble()->abort_command();
  this->ble()->unpair_nuki();
  this->pin_valid_ = false;
  this->pin_checked_ = false;
  this->keypad_cache_valid_ = false;
  this->keypad_entries_.clear();
  this->auth_entries_.clear();
  // Whatever was running or waiting gets its answer, so counters and batches come out even
  std::deque<Operation> dropped;
  dropped.swap(this->queue_);
  if (this->op_active_ && this->op_.done) {
    dropped.push_front(std::move(this->op_));
  }
  this->op_ = Operation{};
  this->op_active_ = false;
  this->op_retry_pending_ = false;
  this->end_attempt_();
  for (auto &op : dropped) {
    if (op.done) {
      op.done(CmdResult::NotPaired);
    }
  }
  // Nothing an answer may have queued is of use without a pairing
  this->queue_.clear();
  this->keypad_refresh_at_ = 0;
  this->log_refresh_at_ = 0;
  this->set_available_(false);
  ESP_LOGI(TAG, "Pairing removed");
}

bool NukiHubComponent::request_action(const std::string &action) {
  if (!this->is_paired()) {
    return false;
  }
  return this->queue_action(action, "");
}

// --------------------------------------------------------------------------------------------
// PIN and time
// --------------------------------------------------------------------------------------------

Operation NukiHubComponent::make_pin_operation_() {
  Operation op;
  op.name = "verify security pin";
  op.step = [this] { return this->ble()->verify_security_pin(); };
  op.done = [this](CmdResult result) {
    this->pin_checked_ = true;
    this->pin_valid_ = result == CmdResult::Success;
    if (this->pin_valid_) {
      ESP_LOGI(TAG, "Security PIN is valid");
    } else if (result == CmdResult::Failed) {
      ESP_LOGE(TAG, "Security PIN is not valid, keypad, authorizations, time control and the log stay unavailable");
    } else {
      // Could not ask, try again with the next state update
      this->pin_checked_ = false;
      this->want_pin_check_ = true;
    }
  };
  return op;
}

// The device tells whether it records its activity log with the number of log entries
Operation NukiHubComponent::make_log_enabled_operation_() {
  Operation op;
  op.name = "query activity log switch";
  // One attempt: it is asked again with the next read of the configuration
  op.retry = false;
  auto enabled = std::make_shared<bool>(false);
  op.step = [this, enabled] { return this->ble()->request_logging_enabled(enabled.get()); };
  op.done = [this, enabled](CmdResult result) {
    if (result != CmdResult::Success) {
      ESP_LOGD(TAG, "%s activity log switch: %s", this->kind(), result_to_string(result));
      return;
    }
    this->publish_("/logEnabled", *enabled ? "1" : "0");
  };
  return op;
}

// "1" or "0": switches the activity log of the device on or off
void NukiHubComponent::handle_log_enabled_action_(const std::string &payload) {
  const uint32_t received_at = millis();
  auto answer = [this, received_at](const char *text) {
    this->publish_result_("/logEnabledResult", "", "", text, false, received_at);
  };
  if (payload != "1" && payload != "0") {
    answer("invalidValue");
    return;
  }
  if (!this->is_paired()) {
    answer("notPaired");
    return;
  }
  // What a change of the configuration needs as well
  if (!this->pin_valid_) {
    answer(this->security_pin_ == 0 ? "noPinSet" : (this->pin_checked_ ? "noValidPinSet" : "configNotReady"));
    return;
  }
  const bool enable = payload == "1";
  Operation op;
  op.name = "switch activity log";
  op.step = [this, enable] { return this->ble()->enable_logging(enable); };
  op.done = [this, enable, received_at](CmdResult result) {
    ESP_LOGI(TAG, "%s activity log %s: %s", this->kind(), enable ? "on" : "off", result_to_string(result));
    this->publish_result_("/logEnabledResult", "", "", result_to_string(result), result == CmdResult::Failed,
                          received_at);
    // Shown as the device reports it then, not as it was sent
    this->want_log_enabled_ = true;
  };
  this->enqueue(std::move(op));
}

Operation NukiHubComponent::make_time_operation_() {
  Operation op;
  op.name = "update time";
#ifdef USE_TIME
  if (this->clock_ == nullptr || !this->pin_valid_) {
    return op;
  }
  ESPTime now = this->clock_->now();
  if (!now.is_valid()) {
    ESP_LOGW(TAG, "NTP Time not valid, not updating the time of the %s", this->kind());
    this->want_time_ = false;
    this->set_timeout("time_retry", 60000, [this] { this->want_time_ = this->update_time_; });
    return op;
  }
  op.step = [this] {
    ESPTime t = this->clock_->now();
    TimeValue value{};
    value.year = t.year;
    value.month = t.month;
    value.day = t.day_of_month;
    value.hour = t.hour;
    value.minute = t.minute;
    value.second = t.second;
    return this->ble()->update_time(value);
  };
#endif
  return op;
}

// --------------------------------------------------------------------------------------------
// Fingerprints (Keypad 2)
// --------------------------------------------------------------------------------------------

Operation NukiHubComponent::make_fingerprint_operation_() {
  Operation op;
  op.name = "read fingerprints";
  this->fingerprint_settling_ = false;
  // The device sends the entries without announcing their number: the list is complete once
  // nothing came for a second
  op.step = [this] {
    if (!this->fingerprint_settling_) {
      CmdResult result = this->ble()->retrieve_fingerprint_entries();
      if (result != CmdResult::Success) {
        return result;
      }
      this->fingerprint_settling_ = true;
      this->fingerprint_last_size_ = this->ble()->get_fingerprint_entry_list_size();
      this->fingerprint_last_change_ = millis();
      return CmdResult::Working;
    }
    const size_t size = this->ble()->get_fingerprint_entry_list_size();
    if (size != this->fingerprint_last_size_) {
      this->fingerprint_last_size_ = size;
      this->fingerprint_last_change_ = millis();
    }
    return millis() - this->fingerprint_last_change_ < 1000 ? CmdResult::Working : CmdResult::Success;
  };
  op.done = [this](CmdResult result) {
    this->fingerprint_settling_ = false;
    if (result != CmdResult::Success) {
      return;
    }
    std::vector<FingerprintEntry> entries;
    this->ble()->get_fingerprint_entries(&entries);
    JsonDocument doc(json_memory());
    JsonArray list = doc.to<JsonArray>();
    for (const auto &entry : entries) {
      json_form::fingerprint_entry(entry, list.add<JsonObject>());
    }
    ESP_LOGI(TAG, "%s fingerprints: %u", this->kind(), (unsigned) entries.size());
#ifdef USE_SENSOR
    if (this->keypad_fingerprints_sensor_ != nullptr) {
      this->keypad_fingerprints_sensor_->publish_state(entries.size());
    }
#endif
    // Nuki Hub's topic, and the one this component had before Nuki Hub had any
    this->publish_json_("/keypad/fingerprintsJson", doc);
    this->publish_json_("/fingerprint/json", doc);
  };
  return op;
}

// --------------------------------------------------------------------------------------------
// Entities of the ESPHome API and Home Assistant discovery over MQTT
// --------------------------------------------------------------------------------------------

void NukiHubComponent::update_entities_() {
#ifdef USE_BINARY_SENSOR
  if (this->available_binary_sensor_ != nullptr) {
    this->available_binary_sensor_->publish_state(this->available_);
  }
  if (this->paired_binary_sensor_ != nullptr) {
    this->paired_binary_sensor_->publish_state(this->is_paired());
  }
  if (this->available_ && this->battery_critical_binary_sensor_ != nullptr) {
    this->battery_critical_binary_sensor_->publish_state(this->battery_critical());
  }
  if (this->available_ && this->keypad_battery_critical_binary_sensor_ != nullptr) {
    this->keypad_battery_critical_binary_sensor_->publish_state(this->keypad_battery_critical());
  }
#endif
#ifdef USE_SENSOR
  if (this->rssi_sensor_ != nullptr && this->is_paired()) {
    this->rssi_sensor_->publish_state(this->ble()->get_rssi());
  }
  if (this->keypad_entries_sensor_ != nullptr && this->keypad_cache_valid_) {
    this->keypad_entries_sensor_->publish_state(this->keypad_entries_.size());
  }
#endif
#ifdef USE_TEXT_SENSOR
  if (this->state_text_sensor_ != nullptr && this->available_) {
    const std::string text = this->state_text();
    if (this->state_text_sensor_->state != text) {
      this->state_text_sensor_->publish_state(text);
    }
  }
  if (this->last_user_text_sensor_ != nullptr && this->last_auth_id_ != 0xFFFFFFFF &&
      this->last_user_text_sensor_->state != this->last_auth_name_) {
    this->last_user_text_sensor_->publish_state(this->last_auth_name_);
  }
#endif
}

void NukiHubComponent::set_ring_entity_(bool ringing) {
#ifdef USE_BINARY_SENSOR
  if (this->ring_binary_sensor_ != nullptr) {
    this->ring_binary_sensor_->publish_state(ringing);
  }
#endif
}

// Available when the Nuki device answers and this ESP32 is connected to the broker: the second
// is the last will of the mqtt: component, without it an entity would stay available while
// the ESP32 is gone
void NukiHubComponent::describe_availability_(JsonObject json) {
#ifdef USE_MQTT
  JsonArray list = json["availability"].to<JsonArray>();
  list.add<JsonObject>()["topic"] = this->topic_("/availability");
  const mqtt::Availability &own = mqtt::global_mqtt_client->get_availability();
  if (!own.topic.empty()) {
    JsonObject client = list.add<JsonObject>();
    client["topic"] = own.topic;
    client["payload_available"] = own.payload_available;
    client["payload_not_available"] = own.payload_not_available;
  }
  json["availability_mode"] = "all";
#endif
}

// One switch per entry of a list that enables and disables it. The state is looked up in the
// list by the entry's id. Switches of entries that are gone are removed.
void NukiHubComponent::publish_list_switches_(ListSwitches &list,
                                              const std::vector<std::pair<uint32_t, std::string>> &entries) {
  if (this->discovery_prefix_.empty() || this->discovery_nuki_id_ == 0) {
    return;
  }
  std::vector<uint32_t> current;
  for (const auto &entry : entries) {
    current.push_back(entry.first);
    const uint32_t hash = fnv1_hash(entry.second);
    auto known = list.hashes.find(entry.first);
    if (known != list.hashes.end() && known->second == hash) {
      continue;
    }
    list.hashes[entry.first] = hash;
    this->publish_list_switch_(list, entry.first, entry.second, false);
  }
  for (uint32_t id : list.published) {
    if (std::find(current.begin(), current.end(), id) == current.end()) {
      this->publish_list_switch_(list, id, "", true);
      list.hashes.erase(id);
    }
  }
  list.published = std::move(current);
  list.listed = true;
}

void NukiHubComponent::publish_list_switch_(ListSwitches &list, uint32_t id, const std::string &name, bool remove) {
#ifdef USE_MQTT
  char uid[24];
  snprintf(uid, sizeof(uid), "nuki_%08" PRIx32, this->discovery_nuki_id_);
  const std::string object = std::string(list.kind) + "_" + to_string(id);
  const std::string topic = this->discovery_prefix_ + "/switch/" + uid + "_" + object + "/config";
  if (remove) {
    this->send_(topic, "", 0, true);
    return;
  }
  const std::string base = this->topic_prefix_ + "/" + this->kind();
  const std::string id_text = to_string(id);
  JsonDocument doc(json_memory());
  JsonObject json = doc.to<JsonObject>();
  json["unique_id"] = std::string(uid) + "_" + object;
  json["name"] = name;
  json["entity_category"] = "config";
  this->describe_availability_(json);
  json["state_topic"] = base + list.list_topic;
  json["value_template"] = std::string("{{ value_json | selectattr('") + list.id_field + "', 'eq', " + id_text +
                           ") | map(attribute='enabled') | first | default(0) }}";
  json["state_on"] = "1";
  json["state_off"] = "0";
  json["command_topic"] = base + list.command_topic;
  const std::string command = std::string("{\"action\":\"update\",\"") + list.id_field + "\":" + id_text + ",\"enabled\":";
  json["payload_on"] = command + "1}";
  json["payload_off"] = command + "0}";
  JsonObject device = json["device"].to<JsonObject>();
  device["identifiers"].to<JsonArray>().add(uid);
  device["name"] = this->discovery_device_name_;
  device["manufacturer"] = "Nuki";
  std::string out;
  serializeJson(doc, out);
  this->send_(topic, out.c_str(), out.size(), true);
#endif
}

void NukiHubComponent::publish_keypad_entry_discovery_(uint16_t code_id, const std::string &name, bool remove) {
#ifdef USE_MQTT
  if (this->discovery_prefix_.empty() || this->discovery_nuki_id_ == 0 || mqtt::global_mqtt_client == nullptr ||
      !mqtt::global_mqtt_client->is_connected()) {
    return;
  }
  char uid[24];
  snprintf(uid, sizeof(uid), "nuki_%08" PRIx32, this->discovery_nuki_id_);
  char object[24];
  snprintf(object, sizeof(object), "keypad_%u", code_id);
  const std::string topic = this->discovery_prefix_ + "/switch/" + uid + "_" + object + "/config";
  if (remove) {
    this->send_(topic, "", 0, true);
    return;
  }
  const std::string base = this->topic_prefix_ + "/" + this->kind();
  JsonDocument doc(json_memory());
  JsonObject json = doc.to<JsonObject>();
  json["unique_id"] = std::string(uid) + "_" + object;
  json["name"] = "Keypad - " + name + " - " + to_string(code_id);
  json["entity_category"] = "diagnostic";
  this->describe_availability_(json);
  json["state_topic"] = base + "/keypad/codes/" + to_string(code_id);
  json["json_attributes_topic"] = base + "/keypad/codes/" + to_string(code_id);
  json["value_template"] = "{{ value_json.enabled }}";
  json["state_on"] = "1";
  json["state_off"] = "0";
  json["command_topic"] = base + "/keypad/actionJson";
  json["payload_on"] = "{\"action\":\"update\",\"codeId\":" + to_string(code_id) + ",\"enabled\":1}";
  json["payload_off"] = "{\"action\":\"update\",\"codeId\":" + to_string(code_id) + ",\"enabled\":0}";
  // With the name: this switch may reach Home Assistant before the device itself does
  JsonObject device = json["device"].to<JsonObject>();
  device["identifiers"].to<JsonArray>().add(uid);
  device["name"] = this->discovery_device_name_;
  device["manufacturer"] = "Nuki";
  std::string out;
  serializeJson(doc, out);
  this->send_(topic, out.c_str(), out.size(), true);
#endif
}

// The sensors read from keypad/infoJson: announced with a keypad, taken back without one
static const char *const KEYPAD_INFO_SENSORS[] = {"keypad_battery_voltage", "keypad_temperature",
                                                  "keypad_firmware_version"};

uint8_t NukiHubComponent::discovery_presence_now_() const {
  return (this->has_keypad() ? NEEDS_KEYPAD : 0) | (this->has_door_sensor() ? NEEDS_DOOR_SENSOR : 0) |
         (this->has_builtin_network() ? NEEDS_BUILTIN_NETWORK : 0) |
         (strcmp(this->kind(), "lock") == 0 ? NEEDS_LOCK : 0);
}

void NukiHubComponent::refresh_discovery_() {
  // While entities are on their way the last of them looks at this itself
  if (this->discovery_nuki_id_ != 0 && this->discovery_published_ &&
      this->discovery_presence_ != this->discovery_presence_now_()) {
    this->publish_discovery_(this->discovery_nuki_id_, this->discovery_device_name_, this->discovery_firmware_);
  }
}

// Entities that only read a topic, and buttons, which only write one
struct DiscoveryEntity {
  const char *component;
  const char *object;
  const char *name;
  const char *topic;
  /// nullptr: the payload as it is. Of a button: what it writes.
  const char *value_template;
  uint8_t needs;
  bool enabled;
  const char *icon;
  const char *device_class;
  const char *state_class;
  const char *unit;
};

static const DiscoveryEntity EXTRA_ENTITIES[] = {
    {"sensor", "last_firmware_update", "Last firmware update", "/info/lastFirmwareUpdateJson",
     "{{ value_json.firmwareVersion }} ({{ value_json.time }})", 0, true, "mdi:update", nullptr, nullptr, nullptr},
    {"sensor", "keypad_last_theft_detection", "Keypad last theft detection", "/keypad/lastTheftDetection", nullptr,
     NEEDS_KEYPAD | NEEDS_LOCK, true, "mdi:shield-alert", nullptr, nullptr, nullptr},
    {"sensor", "keypad_last_error", "Keypad last error", "/keypad/lastErrorJson",
     "{{ value_json.time }} (source {{ value_json.errorSource }})", NEEDS_KEYPAD | NEEDS_LOCK, true,
     "mdi:alert-circle", nullptr, nullptr, nullptr},
    // A change of the keypad's settings the device has not passed on to the keypad yet
    {"binary_sensor", "keypad_update_pending", "Keypad settings update pending", "/keypad/configJson",
     "{{ 'ON' if value_json.updatePending | int == 1 else 'OFF' }}", NEEDS_KEYPAD, false, nullptr, nullptr, nullptr,
     nullptr},
    {"sensor", "keypad_fingerprints", "Keypad fingerprints", "/keypad/fingerprintsJson", "{{ value_json | length }}",
     NEEDS_KEYPAD, true, "mdi:fingerprint", nullptr, "measurement", nullptr},
    // What a Smart Lock counts about itself
    {"sensor", "lock_action_count", "Lock actions", "/statistics/generalJson", "{{ value_json.lockActionCount }}",
     NEEDS_LOCK, true, "mdi:counter", nullptr, "total_increasing", nullptr},
    {"sensor", "unlatch_count", "Unlatch actions", "/statistics/generalJson", "{{ value_json.unlatchCount }}",
     NEEDS_LOCK, true, "mdi:counter", nullptr, "total_increasing", nullptr},
    {"sensor", "unexpected_reboots", "Unexpected reboots", "/statistics/generalJson",
     "{{ value_json.unexpectedReboots }}", NEEDS_LOCK, true, "mdi:restart-alert", nullptr, "total_increasing", nullptr},
    {"sensor", "last_reboot", "Last reboot", "/statistics/generalJson", "{{ value_json.lastReboot }}", NEEDS_LOCK,
     true, "mdi:restart", nullptr, nullptr, nullptr},
    // Of the newest day in the list, wherever the lock puts it
    {"sensor", "daily_lock_actions", "Lock actions (latest day)", "/statistics/dailyJson",
     "{{ (value_json | sort(attribute='date') | last).successfulLockActions }}", NEEDS_LOCK, false,
     "mdi:calendar-today", nullptr, "measurement", nullptr},
    {"sensor", "daily_average_temperature", "Average temperature (latest day)", "/statistics/dailyJson",
     "{{ (value_json | sort(attribute='date') | last).avgTemperature }}", NEEDS_LOCK, false, nullptr, "temperature",
     "measurement", "°C"},
    // The lock's own Wi-Fi and MQTT client
    {"sensor", "builtin_mqtt_host", "Built-in MQTT broker", "/builtin/mqttJson", "{{ value_json.hostName }}",
     NEEDS_BUILTIN_NETWORK | NEEDS_LOCK, false, "mdi:server-network", nullptr, nullptr, nullptr},
    {"button", "builtin_wifi_scan", "Built-in Wi-Fi scan", "/builtin/action", "{\"action\":\"scanWifi\"}",
     NEEDS_BUILTIN_NETWORK | NEEDS_LOCK, false, nullptr, nullptr, nullptr, nullptr},
};

void NukiHubComponent::publish_discovery_(uint32_t nuki_id, const std::string &name, const std::string &firmware) {
  if (nuki_id != this->discovery_nuki_id_ || firmware != this->discovery_firmware_) {
    this->discovery_cursor_ = 0;
  }
  this->discovery_nuki_id_ = nuki_id;
  this->discovery_firmware_ = firmware;
  this->discovery_device_name_ = name.empty() ? std::string("Nuki ") + this->kind() : name;
#ifdef USE_MQTT
  if (this->discovery_published_ && this->discovery_presence_ != this->discovery_presence_now_()) {
    // A keypad or a door sensor was added or removed, or the lock turned out to have Wi-Fi of
    // its own: the entities of that are announced or taken back
    this->discovery_published_ = false;
    this->discovery_cursor_ = 0;
  }
  if (this->discovery_prefix_.empty() || this->discovery_published_ || mqtt::global_mqtt_client == nullptr ||
      !mqtt::global_mqtt_client->is_connected()) {
    return;
  }
  if (!this->discovery_scan_active_) {
    // Switches retained for entries that are gone, from before a restart or a lost connection
    this->discovery_scan_active_ = true;
    char prefix[32];
    snprintf(prefix, sizeof(prefix), "nuki_%08" PRIx32 "_", nuki_id);
    const std::string own = prefix;
    const std::string scan_topic = this->discovery_prefix_ + "/switch/+/config";
    mqtt::global_mqtt_client->subscribe(
        scan_topic,
        [this, own](const std::string &topic, const std::string &payload) {
          const size_t end = topic.rfind('/');
          const size_t start = end == std::string::npos ? std::string::npos : topic.rfind('/', end - 1);
          if (payload.empty() || start == std::string::npos || topic.compare(start + 1, own.size(), own) != 0) {
            return;
          }
          // "<kind>_<id>"
          const std::string object = topic.substr(start + 1 + own.size(), end - start - 1 - own.size());
          const size_t split = object.rfind('_');
          if (split == std::string::npos) {
            return;
          }
          const std::string kind = object.substr(0, split);
          const std::string id = object.substr(split + 1);
          if (!util::is_number(id) || id.size() > 10) {
            return;
          }
          const uint32_t number = strtoul(id.c_str(), nullptr, 10);
          if (kind == "keypad") {
            const uint16_t code_id = number;
            if (std::find(this->keypad_published_ids_.begin(), this->keypad_published_ids_.end(), code_id) !=
                this->keypad_published_ids_.end()) {
              return;
            }
            if (this->keypad_entries_published_ || !this->keypad_topic_per_entry_) {
              this->publish_keypad_entry_discovery_(code_id, "", true);
            } else {
              this->keypad_published_ids_.push_back(code_id);
            }
            return;
          }
          for (ListSwitches *list : {&this->auth_switches_, &this->time_control_switches_}) {
            if (kind != list->kind ||
                std::find(list->published.begin(), list->published.end(), number) != list->published.end()) {
              continue;
            }
            if (list->listed) {
              this->publish_list_switch_(*list, number, "", true);
            } else {
              list->published.push_back(number);
            }
          }
        },
        1);
    this->set_timeout("discovery_scan", 15000, [this, scan_topic] {
      this->discovery_scan_active_ = false;
      if (mqtt::global_mqtt_client != nullptr) {
        mqtt::global_mqtt_client->unsubscribe(scan_topic);
      }
    });
  }
  char uid[24];
  snprintf(uid, sizeof(uid), "nuki_%08" PRIx32, nuki_id);
  const std::string base = this->topic_prefix_ + "/" + this->kind();
  if (this->discovery_cursor_ == 0) {
    // The calls that follow keep to what was there when the first one started
    this->discovery_presence_ = this->discovery_presence_now_();
  }
  const uint8_t present = this->discovery_presence_;

  // A few entities per call, with memory to spare: loop() comes back for the rest. On a
  // board without PSRAM forty of these at once are more than may wait for the broker.
  uint16_t index = 0;
  uint8_t budget = 6;
  bool more = false;
  auto announce = [&](const char *component, const char *object, const std::function<void(JsonObject)> &fill) {
    if (index++ < this->discovery_cursor_) {
      return;
    }
    if (more || budget == 0 || this->outbox_.size() >= 16 || heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < 40000) {
      more = true;
      return;
    }
    budget--;
    this->discovery_cursor_++;
    JsonDocument doc(json_memory());
    JsonObject json = doc.to<JsonObject>();
    json["unique_id"] = std::string(uid) + "_" + object;
    json["object_id"] = std::string(uid) + "_" + object;
    this->describe_availability_(json);
    JsonObject device = json["device"].to<JsonObject>();
    device["identifiers"].to<JsonArray>().add(uid);
    device["name"] = this->discovery_device_name_;
    device["manufacturer"] = "Nuki";
    device["model"] = strcmp(this->kind(), "opener") == 0 ? "Opener" : "Smart Lock";
    device["sw_version"] = firmware;
    fill(json);
    std::string out;
    serializeJson(doc, out);
    const std::string topic = this->discovery_prefix_ + "/" + component + "/" + uid + "/" + object + "/config";
    this->send_(topic, out.c_str(), out.size(), true);
  };
  // Takes an entity back: an empty retained message on its discovery topic
  auto retract = [&](const char *component, const char *object) {
    if (index++ < this->discovery_cursor_) {
      return;
    }
    if (more || budget == 0 || this->outbox_.size() >= 16) {
      more = true;
      return;
    }
    budget--;
    this->discovery_cursor_++;
    const std::string topic = this->discovery_prefix_ + "/" + component + "/" + uid + "/" + object + "/config";
    this->send_(topic, "", 0, true);
  };

  announce("lock", "lock", [&](JsonObject json) {
    json["name"] = nullptr;
    json["state_topic"] = base + "/hastate";
    json["command_topic"] = base + "/action";
    json["state_locked"] = "locked";
    json["state_unlocked"] = "unlocked";
    json["state_locking"] = "locking";
    json["state_unlocking"] = "unlocking";
    json["state_jammed"] = "jammed";
    json["value_template"] = "{{ 'unlocked' if value in ('open', 'opening') else value }}";
    this->describe_for_discovery(json);
  });
  announce("binary_sensor", "battery_critical", [&](JsonObject json) {
    json["name"] = "Battery";
    json["device_class"] = "battery";
    json["entity_category"] = "diagnostic";
    json["state_topic"] = base + "/battery/basicJson";
    json["value_template"] = "{{ 'ON' if value_json.critical | int == 1 else 'OFF' }}";
  });
  announce("binary_sensor", "keypad_battery_critical", [&](JsonObject json) {
    json["name"] = "Keypad battery";
    json["device_class"] = "battery";
    json["entity_category"] = "diagnostic";
    json["state_topic"] = base + "/battery/basicJson";
    json["value_template"] = "{{ 'ON' if value_json.keypadCritical | int == 1 else 'OFF' }}";
  });
  // From keypad/infoJson, which only a device with a keypad is asked for
  const bool keypad = (present & NEEDS_KEYPAD) != 0;
  if (keypad) {
    announce("sensor", "keypad_battery_voltage", [&](JsonObject json) {
      json["name"] = "Keypad battery voltage";
      json["device_class"] = "voltage";
      json["state_class"] = "measurement";
      json["unit_of_measurement"] = "V";
      json["entity_category"] = "diagnostic";
      json["state_topic"] = base + "/keypad/infoJson";
      json["value_template"] = "{{ value_json.batteryVoltage }}";
    });
    announce("sensor", "keypad_temperature", [&](JsonObject json) {
      json["name"] = "Keypad temperature";
      json["device_class"] = "temperature";
      json["state_class"] = "measurement";
      json["unit_of_measurement"] = "°C";
      json["entity_category"] = "diagnostic";
      json["state_topic"] = base + "/keypad/infoJson";
      json["value_template"] = "{{ value_json.temperature }}";
    });
    announce("sensor", "keypad_firmware_version", [&](JsonObject json) {
      json["name"] = "Keypad firmware version";
      json["icon"] = "mdi:counter";
      json["entity_category"] = "diagnostic";
      json["state_topic"] = base + "/keypad/infoJson";
      json["value_template"] = "{{ value_json.firmwareVersion }}";
    });
  } else {
    for (const char *object : KEYPAD_INFO_SENSORS) {
      retract("sensor", object);
    }
  }
  if (strcmp(this->kind(), "opener") != 0) {
    // Only a Smart Lock reports a level and whether it charges
    announce("sensor", "battery_level", [&](JsonObject json) {
      json["name"] = "Battery level";
      json["device_class"] = "battery";
      json["state_class"] = "measurement";
      json["unit_of_measurement"] = "%";
      json["entity_category"] = "diagnostic";
      json["state_topic"] = base + "/battery/basicJson";
      json["value_template"] = "{{ value_json.level }}";
    });
    // Off by default: the flag is there for every lock, a door sensor is not
    announce("binary_sensor", "door_sensor_battery_critical", [&](JsonObject json) {
      json["name"] = "Door sensor battery";
      json["device_class"] = "battery";
      json["entity_category"] = "diagnostic";
      json["enabled_by_default"] = false;
      json["state_topic"] = base + "/battery/basicJson";
      json["value_template"] = "{{ 'ON' if value_json.doorSensorCritical | int == 1 else 'OFF' }}";
    });
    announce("binary_sensor", "battery_charging", [&](JsonObject json) {
      json["name"] = "Battery charging";
      json["device_class"] = "battery_charging";
      json["entity_category"] = "diagnostic";
      json["state_topic"] = base + "/battery/basicJson";
      json["value_template"] = "{{ 'ON' if value_json.charging | int == 1 else 'OFF' }}";
    });
  }
  if (this->has_ring()) {
    announce("binary_sensor", "ring", [&](JsonObject json) {
      json["name"] = "Ring";
      json["state_topic"] = base + "/binaryRing";
      json["payload_on"] = "ring";
      json["payload_off"] = "standby";
    });
  }
  announce("sensor", "rssi", [&](JsonObject json) {
    json["name"] = "Bluetooth signal";
    json["device_class"] = "signal_strength";
    json["unit_of_measurement"] = "dBm";
    json["entity_category"] = "diagnostic";
    json["state_topic"] = base + "/rssi";
  });
  announce("sensor", "last_user", [&](JsonObject json) {
    json["name"] = "Last user";
    json["state_topic"] = base + "/authorizationName";
  });
  announce("sensor", "keypad_entries", [&](JsonObject json) {
    json["name"] = "Keypad entries";
    json["entity_category"] = "diagnostic";
    json["state_topic"] = base + "/keypad/count";
  });
  announce("sensor", "state", [&](JsonObject json) {
    json["name"] = "State";
    json["state_topic"] = base + "/state";
  });
  for (const auto &entity : EXTRA_ENTITIES) {
    if ((entity.needs & NEEDS_LOCK) != 0 && (present & NEEDS_LOCK) == 0) {
      continue;
    }
    if ((entity.needs & ~present) != 0) {
      retract(entity.component, entity.object);
      continue;
    }
    announce(entity.component, entity.object, [&](JsonObject json) {
      json["name"] = entity.name;
      json["entity_category"] = "diagnostic";
      if (strcmp(entity.component, "button") == 0) {
        json["command_topic"] = base + entity.topic;
        json["payload_press"] = entity.value_template;
      } else {
        json["state_topic"] = base + entity.topic;
        if (entity.value_template != nullptr) {
          json["value_template"] = entity.value_template;
        }
      }
      if (!entity.enabled) {
        json["enabled_by_default"] = false;
      }
      if (entity.icon != nullptr) {
        json["icon"] = entity.icon;
      }
      if (entity.device_class != nullptr) {
        json["device_class"] = entity.device_class;
      }
      if (entity.state_class != nullptr) {
        json["state_class"] = entity.state_class;
      }
      if (entity.unit != nullptr) {
        json["unit_of_measurement"] = entity.unit;
      }
    });
  }
  // Settings: read from the configuration topics, written through configuration/action.
  // Those of an accessory have topics of their own and are taken back without it.
  auto announce_setting = [&](const DiscoverySetting &setting) {
    const bool number = setting.max > setting.min;
    const bool select = !setting.options.empty();
    const char *component = select ? "select" : (number ? "number" : "switch");
    if ((setting.needs & NEEDS_LOCK) != 0 && (present & NEEDS_LOCK) == 0) {
      return;
    }
    if ((setting.needs & ~present) != 0) {
      retract(component, setting.id());
      return;
    }
    announce(component, setting.id(), [&](JsonObject json) {
      const std::string key = setting.key;
      // {"<key>":"<value>"}, after what the command needs besides
      const std::string open =
          std::string("{") + (setting.command_prefix != nullptr ? setting.command_prefix : "") + "\"" + key + "\":\"";
      json["name"] = setting.name;
      json["entity_category"] = "config";
      if (setting.state_topic != nullptr) {
        json["state_topic"] = base + setting.state_topic;
        if (!key.empty()) {
          // Not every device reports every one of these
          json["value_template"] = "{{ value_json." + key + " | default('') }}";
        }
      } else {
        json["state_topic"] =
            base + (setting.advanced ? "/configuration/advancedJson" : "/configuration/basicJson");
        json["value_template"] = "{{ value_json." + key + " }}";
      }
      json["command_topic"] =
          base + (setting.command_topic != nullptr ? setting.command_topic : "/configuration/action");
      if (!setting.enabled) {
        json["enabled_by_default"] = false;
      }
      if (setting.icon != nullptr) {
        json["icon"] = setting.icon;
      }
      if (select) {
        JsonArray options = json["options"].to<JsonArray>();
        for (const char *option : setting.options) {
          options.add(option);
        }
        json["command_template"] = open + "{{ value }}\"}";
      } else if (number) {
        json["min"] = setting.min;
        json["max"] = setting.max;
        json["mode"] = "box";
        json["command_template"] = open + "{{ value | int }}\"}";
      } else {
        json["state_on"] = "1";
        json["state_off"] = "0";
        json["payload_on"] = key.empty() ? std::string("1") : open + "1\"}";
        json["payload_off"] = key.empty() ? std::string("0") : open + "0\"}";
      }
    });
  };
  if ((present & NEEDS_LOCK) != 0) {
    // What a Smart Lock's activity log switch was announced as before it got its own topic
    retract("switch", "loggingEnabled");
  }
  for (const auto &setting : this->discovery_settings()) {
    announce_setting(setting);
  }
  for (const auto &setting : this->extra_settings()) {
    announce_setting(setting);
  }
  this->discovery_at_ = millis();
  this->discovery_pending_ = more;
  if (more) {
    return;
  }
  this->discovery_published_ = true;
  ESP_LOGI(TAG, "Announced the %s to Home Assistant on %s", this->kind(), this->discovery_prefix_.c_str());
  if (this->discovery_presence_ != this->discovery_presence_now_()) {
    // Changed while the entities were on their way: once more
    this->discovery_published_ = false;
    this->discovery_cursor_ = 0;
    this->discovery_pending_ = true;
  }
#endif
}

// --------------------------------------------------------------------------------------------
// Authorizations
// --------------------------------------------------------------------------------------------

std::string NukiHubComponent::auth_name_(uint32_t auth_id) const {
  for (const auto &entry : this->auth_entries_) {
    if (entry.authId == auth_id) {
      return util::fixed_string(entry.name, sizeof(entry.name));
    }
  }
  return "";
}

Operation NukiHubComponent::make_auth_operation_() {
  Operation op;
  op.name = "read authorizations";
  op.step = [this] { return this->ble()->retrieve_authorization_entries(0, this->max_auth_entries_); };
  op.done = [this](CmdResult result) {
    if (result != CmdResult::Success) {
      return;
    }
    this->ble()->get_authorization_entries(&this->auth_entries_);
    std::sort(this->auth_entries_.begin(), this->auth_entries_.end(),
              [](const AuthorizationEntry &a, const AuthorizationEntry &b) { return a.authId < b.authId; });
    for (auto &entry : this->auth_entries_) {
      entry.name[sizeof(entry.name) - 1] = 0;
    }
    this->publish_auth_();
    std::vector<std::pair<uint32_t, std::string>> switches;
    for (const auto &entry : this->auth_entries_) {
      switches.emplace_back(entry.authId, "Authorization - " + util::fixed_string(entry.name, sizeof(entry.name)));
    }
    this->publish_list_switches_(this->auth_switches_, switches);
  };
  return op;
}

void NukiHubComponent::publish_auth_() {
  JsonDocument doc(json_memory());
  JsonArray list = doc.to<JsonArray>();
  char dt[20];
  char tod[6];
  for (const auto &entry : this->auth_entries_) {
    JsonObject json = list.add<JsonObject>();
    json["authId"] = entry.authId;
    json["idType"] = entry.idType;
    json["enabled"] = entry.enabled;
    json["name"] = util::fixed_string(entry.name, sizeof(entry.name));
    json["remoteAllowed"] = entry.remoteAllowed;
    util::date_time(dt, entry.createdYear, entry.createdMonth, entry.createdDay, entry.createdHour,
                    entry.createdMinute, entry.createdSecond);
    json["dateCreated"] = dt;
    json["lockCount"] = entry.lockCount;
    util::date_time(dt, entry.lastActYear, entry.lastActMonth, entry.lastActDay, entry.lastActHour,
                    entry.lastActMinute, entry.lastActSecond);
    json["dateLastActive"] = dt;
    json["timeLimited"] = entry.timeLimited;
    util::date_time(dt, entry.allowedFromYear, entry.allowedFromMonth, entry.allowedFromDay, entry.allowedFromHour,
                    entry.allowedFromMinute, entry.allowedFromSecond);
    json["allowedFrom"] = dt;
    util::date_time(dt, entry.allowedUntilYear, entry.allowedUntilMonth, entry.allowedUntilDay,
                    entry.allowedUntilHour, entry.allowedUntilMinute, entry.allowedUntilSecond);
    json["allowedUntil"] = dt;
    util::weekdays_to_json(entry.allowedWeekdays, json["allowedWeekdays"].to<JsonArray>());
    util::time_of_day(tod, entry.allowedFromTimeHour, entry.allowedFromTimeMin);
    json["allowedFromTime"] = tod;
    util::time_of_day(tod, entry.allowedUntilTimeHour, entry.allowedUntilTimeMin);
    json["allowedUntilTime"] = tod;
  }
  this->publish_json_("/authorization/json", doc);
}

void NukiHubComponent::handle_auth_action_(const std::string &payload) {
  const std::string request_id = util::request_id(payload);
  const uint32_t received_at = millis();
  auto answer = [this, &request_id, received_at](const char *text) {
    this->answer_command_("/authorization", request_id, "", text, false, received_at);
  };

  if (!this->pin_valid_) {
    answer(this->security_pin_ == 0 ? "noPinSet" : "noValidPinSet");
    return;
  }
  JsonDocument json(json_memory());
  if (deserializeJson(json, payload) || !json.is<JsonObjectConst>()) {
    answer("invalidJson");
    return;
  }
  if (!json["action"].is<const char *>()) {
    answer("noActionSet");
    return;
  }
  const std::string action = json["action"].as<const char *>();
  const uint32_t auth_id = json["authId"].as<unsigned int>();
  if (action == "add") {
    // A new authorization is permanent access to the Nuki device for whoever holds its key:
    // only with authorization_add: true
    if (!this->authorization_add_) {
      answer("addNotSupported");
      return;
    }
    if (!json["name"].is<const char *>() || strlen(json["name"].as<const char *>()) == 0) {
      answer("noNameSet");
      return;
    }
    NewAuthorizationEntry e{};
    strncpy((char *) e.name, json["name"].as<const char *>(), sizeof(e.name));
    const std::string type = json["type"] | "app";
    if (type == "app") {
      e.idType = 0;
    } else if (type == "bridge") {
      e.idType = 1;
    } else if (type == "fob") {
      e.idType = 2;
    } else if (type == "keypad") {
      e.idType = 3;
    } else {
      answer("invalidType");
      return;
    }
    const std::string key = json["sharedKey"] | "";
    const bool generated = key.empty();
    if (generated) {
      esp_fill_random(e.sharedKey, sizeof(e.sharedKey));
    } else if (key.size() != 2 * sizeof(e.sharedKey) || !parse_hex(key, e.sharedKey, sizeof(e.sharedKey))) {
      answer("invalidSharedKey");
      return;
    }
    e.remoteAllowed = json["remoteAllowed"].as<unsigned int>() == 1 ? 1 : 0;
    const std::string name = json["name"].as<const char *>();
    std::string key_hex;
    for (uint8_t byte : e.sharedKey) {
      char pair[3];
      snprintf(pair, sizeof(pair), "%02x", byte);
      key_hex += pair;
    }
    Operation add;
    add.name = "add authorization";
    add.step = [this, e] { return this->ble()->add_authorization_entry(e); };
    add.done = [this, request_id, received_at, name, key_hex, generated](CmdResult result) {
      if (result == CmdResult::Success) {
        // The key is what the new client needs; one made here is told once, not retained
        JsonDocument doc(json_memory());
        doc["name"] = name;
        if (!request_id.empty()) {
          doc["requestId"] = request_id;
        }
        if (generated) {
          doc["sharedKey"] = key_hex;
        }
        this->publish_json_("/authorization/added", doc, false);
      }
      this->answer_command_("/authorization", request_id, "add", result_to_string(result), result == CmdResult::Failed,
                            received_at);
      this->want_auth_ = true;
    };
    this->enqueue(std::move(add));
    return;
  }
  if (action != "update" && action != "delete") {
    answer("invalidAction");
    return;
  }
  if (auth_id == 0) {
    answer("noAuthIdSet");
    return;
  }
  const AuthorizationEntry *existing = nullptr;
  for (const auto &entry : this->auth_entries_) {
    if (entry.authId == auth_id) {
      existing = &entry;
    }
  }
  if (existing == nullptr) {
    answer("noExistingAuthIdSet");
    return;
  }

  Operation op;
  if (action == "delete") {
    op.name = "delete authorization";
    op.step = [this, auth_id] { return this->ble()->delete_authorization_entry(auth_id); };
  } else {
    UpdatedAuthorizationEntry e{};
    e.authId = auth_id;
    memcpy(e.name, existing->name, sizeof(e.name));
    e.enabled = existing->enabled;
    e.remoteAllowed = existing->remoteAllowed;
    e.timeLimited = existing->timeLimited;
    e.allowedFromYear = existing->allowedFromYear;
    e.allowedFromMonth = existing->allowedFromMonth;
    e.allowedFromDay = existing->allowedFromDay;
    e.allowedFromHour = existing->allowedFromHour;
    e.allowedFromMinute = existing->allowedFromMinute;
    e.allowedFromSecond = existing->allowedFromSecond;
    e.allowedUntilYear = existing->allowedUntilYear;
    e.allowedUntilMonth = existing->allowedUntilMonth;
    e.allowedUntilDay = existing->allowedUntilDay;
    e.allowedUntilHour = existing->allowedUntilHour;
    e.allowedUntilMinute = existing->allowedUntilMinute;
    e.allowedUntilSecond = existing->allowedUntilSecond;
    e.allowedWeekdays = existing->allowedWeekdays;
    e.allowedFromTimeHour = existing->allowedFromTimeHour;
    e.allowedFromTimeMin = existing->allowedFromTimeMin;
    e.allowedUntilTimeHour = existing->allowedUntilTimeHour;
    e.allowedUntilTimeMin = existing->allowedUntilTimeMin;

    if (json["name"].is<JsonVariantConst>()) {
      const std::string name = util::as_text(json["name"]);
      if (!name.empty()) {
        memset(e.name, 0, sizeof(e.name));
        memcpy(e.name, name.c_str(), std::min(name.size(), sizeof(e.name)));
      }
    }
    if (json["enabled"].is<JsonVariantConst>()) {
      e.enabled = json["enabled"].as<unsigned int>() ? 1 : 0;
    }
    if (json["remoteAllowed"].is<JsonVariantConst>()) {
      e.remoteAllowed = json["remoteAllowed"].as<unsigned int>() ? 1 : 0;
    }
    if (json["timeLimited"].is<JsonVariantConst>()) {
      e.timeLimited = json["timeLimited"].as<unsigned int>() == 1 ? 1 : 0;
    }
    if (e.timeLimited == 1) {
      uint16_t dt[6];
      uint8_t tod[2];
      const std::string from = util::as_text(json["allowedFrom"]);
      if (!from.empty()) {
        if (!util::parse_date_time(from, dt)) {
          answer("invalidAllowedFrom");
          return;
        }
        e.allowedFromYear = dt[0];
        e.allowedFromMonth = dt[1];
        e.allowedFromDay = dt[2];
        e.allowedFromHour = dt[3];
        e.allowedFromMinute = dt[4];
        e.allowedFromSecond = dt[5];
      }
      const std::string until = util::as_text(json["allowedUntil"]);
      if (!until.empty()) {
        if (!util::parse_date_time(until, dt)) {
          answer("invalidAllowedUntil");
          return;
        }
        e.allowedUntilYear = dt[0];
        e.allowedUntilMonth = dt[1];
        e.allowedUntilDay = dt[2];
        e.allowedUntilHour = dt[3];
        e.allowedUntilMinute = dt[4];
        e.allowedUntilSecond = dt[5];
      }
      const std::string from_time = util::as_text(json["allowedFromTime"]);
      if (!from_time.empty()) {
        if (!util::parse_time_of_day(from_time, tod)) {
          answer("invalidAllowedFromTime");
          return;
        }
        e.allowedFromTimeHour = tod[0];
        e.allowedFromTimeMin = tod[1];
      }
      const std::string until_time = util::as_text(json["allowedUntilTime"]);
      if (!until_time.empty()) {
        if (!util::parse_time_of_day(until_time, tod)) {
          answer("invalidAllowedUntilTime");
          return;
        }
        e.allowedUntilTimeHour = tod[0];
        e.allowedUntilTimeMin = tod[1];
      }
      if (json["allowedWeekdays"].is<JsonVariantConst>()) {
        e.allowedWeekdays = util::weekdays_from_json(json["allowedWeekdays"]);
      }
    }
    op.name = "update authorization";
    op.step = [this, e] { return this->ble()->update_authorization_entry(e); };
  }
  op.done = [this, request_id, action, received_at](CmdResult result) {
    this->answer_command_("/authorization", request_id, action, result_to_string(result), result == CmdResult::Failed,
                          received_at);
    this->want_auth_ = true;
  };
  this->enqueue(std::move(op));
}

// --------------------------------------------------------------------------------------------
// Activity log
// --------------------------------------------------------------------------------------------

bool NukiHubComponent::log_marker_ready_() const {
#ifdef USE_MQTT
  // Wait for the retained marker of the previous run, so entries it covers aren't sent again
  if (this->log_marker_known_) {
    return true;
  }
  return this->mqtt_was_connected_ && (int32_t) (millis() - this->log_marker_deadline_) >= 0;
#else
  return true;
#endif
}

void NukiHubComponent::publish_log_marker_() {
  this->publish_int_("/lastRollingLog", this->log_marker_);
  if (this->log_marker_in_flash_) {
    this->log_marker_pref_.save(&this->log_marker_);
  }
}

void NukiHubComponent::publish_event_(const char *type, JsonObject entry) {
  JsonDocument doc(json_memory());
  JsonObject json = doc.to<JsonObject>();
  for (JsonPair field : entry) {
    json[field.key()] = field.value();
  }
  char time[20];
  util::date_time(time, entry["timeYear"].as<int>(), entry["timeMonth"].as<int>(), entry["timeDay"].as<int>(),
                  entry["timeHour"].as<int>(), entry["timeMinute"].as<int>(), entry["timeSecond"].as<int>());
  json["time"] = time;
  std::string topic = "/event/";
  topic += type;
  this->publish_json_(topic.c_str(), doc, false);
  if (strcmp(type, "keypad") == 0 && strcmp(entry["completionStatus"] | "", "invalidCode") == 0) {
    this->note_invalid_code_();
  }
}

// Several wrong codes within a short time: someone is guessing
void NukiHubComponent::publish_last_firmware_update_(const char *time, const uint8_t *version) {
  JsonDocument doc(json_memory());
  JsonObject json = doc.to<JsonObject>();
  json["time"] = time;
  json_form::firmware_update(version, json);
  this->publish_json_("/info/lastFirmwareUpdateJson", doc);
}

void NukiHubComponent::note_invalid_code_() {
  if (this->invalid_code_alert_count_ == 0) {
    return;
  }
  const uint32_t now = millis();
  this->invalid_code_times_.push_back(now);
  this->invalid_code_times_.erase(
      std::remove_if(this->invalid_code_times_.begin(), this->invalid_code_times_.end(),
                     [this, now](uint32_t t) { return now - t > this->invalid_code_alert_window_ * 1000; }),
      this->invalid_code_times_.end());
  if (this->invalid_code_times_.size() < this->invalid_code_alert_count_) {
    return;
  }
  ESP_LOGW(TAG, "%u wrong keypad codes within %" PRIu32 " seconds", (unsigned) this->invalid_code_times_.size(),
           this->invalid_code_alert_window_);
  JsonDocument json(json_memory());
  json["count"] = this->invalid_code_times_.size();
  json["windowSeconds"] = this->invalid_code_alert_window_;
  this->publish_json_("/event/invalidCodes", json, false);
  this->invalid_code_times_.clear();
}

// The Nuki device is advertising, but no command got through for a long time: the Bluetooth
// stack of the ESP32 is the likely cause, and a restart the remedy Nuki Hub uses as well.
void NukiHubComponent::check_bluetooth_watchdog_(uint32_t now) {
  if (this->bluetooth_watchdog_ == 0 || !this->is_paired() || this->beacon_lost_ || this->consecutive_failures_ < 5) {
    return;
  }
  if (now - this->last_success_ < this->bluetooth_watchdog_ * 1000) {
    return;
  }
  ESP_LOGE(TAG, "No command reached the %s for %" PRIu32 " seconds although it is advertising, restarting",
           this->kind(), this->bluetooth_watchdog_);
  uint8_t reason = RESTART_REASON_BLUETOOTH;
  this->restart_reason_pref_.save(&reason);
  global_preferences->sync();
  if (this->maintenance_enabled_) {
    this->publish_hub_("/maintenance/mqttConnectionState", "offline");
  }
  this->bluetooth_watchdog_ = 0;
  this->set_timeout("restart", 500, [] { App.safe_reboot(); });
}

// --------------------------------------------------------------------------------------------
// Helpers
// --------------------------------------------------------------------------------------------

namespace util {

void date_time(char *out, int year, int month, int day, int hour, int minute, int second) {
  snprintf(out, 20, "%04u-%02u-%02u %02u:%02u:%02u", (unsigned) year % 10000, (unsigned) month % 100,
           (unsigned) day % 100, (unsigned) hour % 100, (unsigned) minute % 100, (unsigned) second % 100);
}

void time_of_day(char *out, int hour, int minute) {
  snprintf(out, 6, "%02u:%02u", (unsigned) hour % 100, (unsigned) minute % 100);
}

static const char *const WEEKDAYS[7] = {"mon", "tue", "wed", "thu", "fri", "sat", "sun"};

void weekdays_to_json(uint8_t weekdays, JsonArray array) {
  for (int i = 0; i < 7; i++) {
    if (weekdays & (0x40 >> i)) {
      array.add(WEEKDAYS[i]);
    }
  }
}

uint8_t weekdays_from_json(JsonVariantConst value) {
  std::string text;
  if (value.is<JsonArrayConst>()) {
    for (JsonVariantConst item : value.as<JsonArrayConst>()) {
      text += as_text(item);
      text += ' ';
    }
  } else {
    text = as_text(value);
  }
  uint8_t weekdays = 0;
  for (int i = 0; i < 7; i++) {
    if (text.find(WEEKDAYS[i]) != std::string::npos) {
      weekdays |= (0x40 >> i);
    }
  }
  return weekdays;
}

std::string fixed_string(const uint8_t *data, size_t size) {
  size_t len = 0;
  while (len < size && data[len] != 0) {
    len++;
  }
  std::string text(reinterpret_cast<const char *>(data), len);
  // Bytes that are not valid UTF-8 would make the JSON payload undecodable
  size_t i = 0;
  while (i < text.size()) {
    const uint8_t c = static_cast<uint8_t>(text[i]);
    size_t n = 0;
    if (c >= 0x20 && c < 0x7F) {
      n = 1;
    } else if (c >= 0xC2 && c <= 0xDF) {
      n = 2;
    } else if (c >= 0xE0 && c <= 0xEF) {
      n = 3;
    } else if (c >= 0xF0 && c <= 0xF4) {
      n = 4;
    }
    bool valid = n > 0 && i + n <= text.size();
    for (size_t k = 1; valid && k < n; k++) {
      valid = (static_cast<uint8_t>(text[i + k]) & 0xC0) == 0x80;
    }
    if (valid && n > 1) {
      const uint8_t c1 = static_cast<uint8_t>(text[i + 1]);
      if ((c == 0xE0 && c1 < 0xA0) || (c == 0xED && c1 > 0x9F) || (c == 0xF0 && c1 < 0x90) || (c == 0xF4 && c1 > 0x8F)) {
        valid = false;
      }
    }
    if (valid) {
      i += n;
    } else {
      text[i] = '?';
      i++;
    }
  }
  return text;
}

static bool digits(const std::string &text, size_t pos, size_t count, unsigned *out) {
  unsigned value = 0;
  for (size_t i = pos; i < pos + count; i++) {
    if (text[i] < '0' || text[i] > '9') {
      return false;
    }
    value = value * 10 + (text[i] - '0');
  }
  *out = value;
  return true;
}

bool parse_date_time(const std::string &text, uint16_t *out) {
  unsigned v[6];
  if (text.size() != 19 || text[4] != '-' || text[7] != '-' || (text[10] != ' ' && text[10] != 'T') ||
      text[13] != ':' || text[16] != ':') {
    return false;
  }
  if (!digits(text, 0, 4, &v[0]) || !digits(text, 5, 2, &v[1]) || !digits(text, 8, 2, &v[2]) ||
      !digits(text, 11, 2, &v[3]) || !digits(text, 14, 2, &v[4]) || !digits(text, 17, 2, &v[5])) {
    return false;
  }
  if (v[0] < 2000 || v[0] > 3000 || v[1] < 1 || v[1] > 12 || v[2] < 1 || v[2] > 31 || v[3] > 23 || v[4] > 59 ||
      v[5] > 59) {
    return false;
  }
  for (int i = 0; i < 6; i++) {
    out[i] = v[i];
  }
  return true;
}

bool parse_time_of_day(const std::string &text, uint8_t *out) {
  unsigned hour, minute;
  if (text.size() != 5 || text[2] != ':' || !digits(text, 0, 2, &hour) || !digits(text, 3, 2, &minute) || hour > 23 || minute > 59) {
    return false;
  }
  out[0] = hour;
  out[1] = minute;
  return true;
}

std::string as_text(JsonVariantConst value) {
  if (value.isNull()) {
    return "";
  }
  if (value.is<const char *>()) {
    return value.as<const char *>();
  }
  std::string out;
  serializeJson(value, out);
  return out;
}

bool same_setting(const std::string &written, const std::string &read) {
  if (written == read) {
    return true;
  }
  char *written_end, *read_end;
  const double written_number = strtod(written.c_str(), &written_end);
  const double read_number = strtod(read.c_str(), &read_end);
  const bool written_numeric = !written.empty() && *written_end == 0;
  const bool read_numeric = !read.empty() && *read_end == 0;
  if (written_numeric && read_numeric) {
    return fabs(written_number - read_number) < 0.0005;
  }
  uint8_t written_time[2], read_time[2];
  if (parse_time_of_day(written, written_time) && parse_time_of_day(read, read_time)) {
    return written_time[0] == read_time[0] && written_time[1] == read_time[1];
  }
  // Two different names are a difference; a number against a name is not comparable
  return written_numeric != read_numeric;
}

std::string request_id(const std::string &payload) {
  if (payload.find("requestId") == std::string::npos) {
    return "";
  }
  JsonDocument json(json_memory());
  if (deserializeJson(json, payload)) {
    return "";
  }
  return as_text(json["requestId"]);
}

bool is_number(const std::string &text) {
  if (text.empty() || text.size() > 10) {
    return false;
  }
  return std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
}

}  // namespace util

}  // namespace esphome::nuki_hub
