#include "nuki_hub_lock.h"

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <cstdlib>
#include <memory>

namespace esphome::nuki_hub {

static const char *const TAG = "nuki_hub.door_sensor";

// --------------------------------------------------------------------------------------------
// The JSON form, as Nuki Hub publishes it
// --------------------------------------------------------------------------------------------

namespace json_form {

void door_sensor_config(const DoorSensorConfig &config, JsonObject json) {
  json["enabled"] = config.enabled;
  json["doorAjarTimeout"] = config.doorAjarTimeout;
  if (config.doorAjarLoggingEnabled != 255) {
    json["doorAjarLoggingEnabled"] = config.doorAjarLoggingEnabled;
  }
  if (config.doorStatusMismatchLoggingEnabled != 255) {
    json["doorStatusMismatchLoggingEnabled"] = config.doorStatusMismatchLoggingEnabled;
  }
}

}  // namespace json_form

// --------------------------------------------------------------------------------------------
// Smart Lock: the settings of its door sensor
// --------------------------------------------------------------------------------------------

void NukiHubLock::register_device_handlers() {
  this->subscribe_("/doorSensor/configAction", [this](const std::string &payload) {
    if (payload.empty() || payload == "--") {
      return;
    }
    this->handle_door_sensor_config_action_(payload);
  });
}

void NukiHubLock::reset_device_command_topics() { this->publish_("/doorSensor/configAction", "--"); }

Operation NukiHubLock::make_door_sensor_config_operation() {
  Operation op;
  if (!this->door_sensor_present_ || !this->door_sensor_config_supported_) {
    return op;
  }
  op.name = "query door sensor settings";
  op.retry = false;
  op.step = [this] { return this->nuki_lock_.request_door_sensor_config(&this->door_sensor_config_); };
  op.done = [this](CmdResult result) {
    if (result == CmdResult::Failed) {
      ESP_LOGI(TAG, "The lock has no door sensor settings, not asking again until the restart");
      this->door_sensor_config_supported_ = false;
    }
    if (result != CmdResult::Success) {
      return;
    }
    JsonDocument json(json_memory());
    json_form::door_sensor_config(this->door_sensor_config_, json.to<JsonObject>());
    this->publish_json_("/doorSensor/configJson", json);
  };
  return op;
}

// {"doorAjarTimeout": 30}: any of enabled, doorAjarTimeout, doorAjarLoggingEnabled and
// doorStatusMismatchLoggingEnabled, as a number or as text. The lock takes them together, so
// the ones not named are written as they were just read.
void NukiHubLock::handle_door_sensor_config_action_(const std::string &payload) {
  const std::string request_id = util::request_id(payload);
  const uint32_t received_at = millis();
  auto answer = [this, &request_id, received_at](const char *text) {
    this->answer_on_("/doorSensor/configCommandResult", "/doorSensor/configResult", request_id, "", text, false,
                     received_at);
  };

  JsonDocument json(json_memory());
  if (deserializeJson(json, payload) || !json.is<JsonObjectConst>()) {
    answer("invalidJson");
    return;
  }
  static const size_t SETTINGS = 4;
  struct Write {
    // -1: not named in the command
    int16_t values[SETTINGS] = {-1, -1, -1, -1};
    uint8_t stage = 0;
    DoorSensorConfig config{};
    const char *verdict = nullptr;
  };
  auto write = std::make_shared<Write>();
  static const char *const KEYS[SETTINGS] = {"enabled", "doorAjarTimeout", "doorAjarLoggingEnabled",
                                             "doorStatusMismatchLoggingEnabled"};
  static const uint8_t HIGHEST[SETTINGS] = {1, 255, 1, 1};
  for (size_t i = 0; i < SETTINGS; i++) {
    JsonVariantConst value = json[KEYS[i]];
    if (value.isNull()) {
      continue;
    }
    const std::string text = util::as_text(value);
    if (!util::is_number(text) || text.size() > 3 || strtoul(text.c_str(), nullptr, 10) > HIGHEST[i]) {
      answer("invalidValue");
      return;
    }
    write->values[i] = strtoul(text.c_str(), nullptr, 10);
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

  Operation op;
  op.name = "change door sensor settings";
  op.step = [this, write] {
    if (write->stage == 0) {
      CmdResult result = this->nuki_lock_.request_door_sensor_config(&write->config);
      if (result == CmdResult::Failed) {
        write->verdict = "noDoorSensorConfig";
      }
      if (result != CmdResult::Success) {
        return result;
      }
      uint8_t *const fields[SETTINGS] = {&write->config.enabled, &write->config.doorAjarTimeout,
                                         &write->config.doorAjarLoggingEnabled,
                                         &write->config.doorStatusMismatchLoggingEnabled};
      // The two logging switches exist on a lock that reports both, nowhere else
      const bool logging = *fields[2] != 255 && *fields[3] != 255;
      if (!logging && (write->values[2] >= 0 || write->values[3] >= 0)) {
        write->verdict = "notSupported";
        return CmdResult::Failed;
      }
      for (size_t i = 0; i < (logging ? SETTINGS : 2); i++) {
        if (write->values[i] >= 0) {
          *fields[i] = (uint8_t) write->values[i];
        }
        if (*fields[i] > HIGHEST[i]) {
          // A value the lock itself reported and would not take back
          write->verdict = "invalidValue";
          return CmdResult::Failed;
        }
      }
      if (!logging) {
        *fields[2] = *fields[3] = 255;
      }
      write->stage = 1;
      return CmdResult::Working;
    }
    return this->nuki_lock_.set_door_sensor_config(write->config);
  };
  op.done = [this, write, request_id, received_at](CmdResult result) {
    ESP_LOGI(TAG, "Door sensor settings change: %s",
             write->verdict != nullptr ? write->verdict : result_to_string(result));
    this->answer_on_("/doorSensor/configCommandResult", "/doorSensor/configResult", request_id, "",
                     write->verdict != nullptr ? write->verdict : result_to_string(result),
                     write->verdict == nullptr && result == CmdResult::Failed, received_at);
    if (result == CmdResult::Success) {
      // The lock answers this, whatever it said before
      this->door_sensor_config_supported_ = true;
      this->want_door_sensor_config_ = true;
    }
  };
  this->enqueue(std::move(op));
}

}  // namespace esphome::nuki_hub
