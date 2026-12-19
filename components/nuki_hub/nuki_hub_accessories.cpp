#include "nuki_hub.h"

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace esphome::nuki_hub {

static const char *const TAG = "nuki_hub.accessories";

// --------------------------------------------------------------------------------------------
// The JSON forms, as Nuki Hub publishes them
// --------------------------------------------------------------------------------------------

namespace json_form {

void accessory_info(const AccessoryInfo &info, JsonObject json) {
  char dt[20];
  char version[16];
  json["nukiId"] = info.accessoryNukiId;
  json["type"] = info.accessoryType;
  snprintf(version, sizeof(version), "%d.%d.%d", info.firmwareVersion[0], info.firmwareVersion[1],
           info.firmwareVersion[2]);
  json["firmwareVersion"] = version;
  snprintf(version, sizeof(version), "%d.%d", info.hardwareRevision[0], info.hardwareRevision[1]);
  json["hardwareRevision"] = version;
  json["batteryVoltage"] = info.mostRecentBatteryVoltage / 1000.0;
  json["temperature"] = (int8_t) info.mostRecentTemperature;
  util::date_time(dt, info.dateYear, info.dateMonth, info.dateDay, info.dateHour, info.dateMinute, info.dateSecond);
  json["lastUpdate"] = dt;
}

void keypad2_config(const Keypad2Config &config, JsonObject json) {
  json["updatePending"] = config.updatePending;
  json["ledBrightness"] = config.ledBrightness;
  json["batteryType"] = config.batteryType;
  json["buttonMode"] = config.buttonMode;
  json["lockAction"] = config.lockAction;
  if (config.nfcMode != 255) {
    json["nfcMode"] = config.nfcMode;
    json["nfcPollingInterval"] = config.nfcPollingInterval;
  }
  if (config.theftDetection != 255) {
    json["theftDetection"] = config.theftDetection;
  }
}

void fingerprint_entry(const FingerprintEntry &entry, JsonObject json) {
  char id[sizeof(entry.fingerprintId) * 2 + 1];
  for (size_t i = 0; i < sizeof(entry.fingerprintId); i++) {
    snprintf(&id[i * 2], 3, "%02x", entry.fingerprintId[i]);
  }
  json["fingerprintId"] = id;
  json["keypadCodeId"] = entry.keypadCodeId;
  json["name"] = util::fixed_string(entry.name, sizeof(entry.name));
}

bool fingerprint_id_from_hex(const char *hex, uint8_t out[32]) {
  if (hex == nullptr || strlen(hex) != 64) {
    return false;
  }
  for (size_t i = 0; i < 64; i++) {
    const char c = hex[i];
    uint8_t nibble;
    if (c >= '0' && c <= '9') {
      nibble = c - '0';
    } else if (c >= 'a' && c <= 'f') {
      nibble = c - 'a' + 10;
    } else if (c >= 'A' && c <= 'F') {
      nibble = c - 'A' + 10;
    } else {
      return false;
    }
    out[i / 2] = (i % 2 == 0) ? (uint8_t) (nibble << 4) : (uint8_t) (out[i / 2] | nibble);
  }
  return true;
}

void firmware_update(const uint8_t *version, JsonObject json) {
  char text[16];
  snprintf(text, sizeof(text), "%d.%d.%d", version[0], version[1], version[2]);
  json["firmwareVersion"] = text;
}

void keypad_error(const uint8_t *data, JsonObject json) {
  json["errorSource"] = data[0];
  json["completionStatus"] = data[1];
}

void lock_log_data(uint8_t type, const uint8_t *data, JsonObject json) {
  switch (type) {
    case 0x08:  // door sensor warning
      json["warningType"] = data[0];
      json["ajarTimeout"] = data[1];
      break;
    case 0x09:  // keypad error
      keypad_error(data, json);
      break;
    case 0x0A:  // firmware update
      firmware_update(data, json);
      break;
    case 0x0C:  // firmware update error
      json["error"] = data[0];
      break;
    case 0x0E:  // keypad theft detection
      json["completionStatus"] = data[0];
      break;
    default:
      break;
  }
}

}  // namespace json_form

// --------------------------------------------------------------------------------------------
// Keypad 2: what the device last heard from it
// --------------------------------------------------------------------------------------------

Operation NukiHubComponent::make_keypad_info_operation_() {
  Operation op;
  op.name = "query keypad info";
  // One attempt: a device with a Keypad 1 refuses this every time
  op.retry = false;
  op.step = [this] {
    return this->ble()->request_accessory_info((uint8_t) AccessoryType::Keypad2, &this->keypad_info_);
  };
  op.done = [this](CmdResult result) {
    if (result != CmdResult::Success) {
      ESP_LOGD(TAG, "%s keypad info: %s", this->kind(), result_to_string(result));
      return;
    }
    JsonDocument json(json_memory());
    json_form::accessory_info(this->keypad_info_, json.to<JsonObject>());
    this->publish_json_("/keypad/infoJson", json);
  };
  return op;
}

void NukiHubComponent::answer_on_(const char *plain_topic, const char *json_topic, const std::string &request_id,
                                  const std::string &action, const char *result, bool refused_by_device,
                                  uint32_t received_at) {
  this->publish_(plain_topic, this->interrupted_ && strcmp(result, "error") == 0 ? "interrupted" : result);
  this->publish_result_(json_topic, request_id, action, result, refused_by_device, received_at);
}

// --------------------------------------------------------------------------------------------
// Keypad 2: its settings
// --------------------------------------------------------------------------------------------

Operation NukiHubComponent::make_keypad_config_operation_() {
  Operation op;
  op.name = "query keypad settings";
  // One attempt: a device with a Keypad 1 has no such settings
  op.retry = false;
  op.step = [this] { return this->ble()->request_keypad2_config(&this->keypad_config_); };
  op.done = [this](CmdResult result) {
    if (result != CmdResult::Success) {
      ESP_LOGD(TAG, "%s keypad settings: %s", this->kind(), result_to_string(result));
      return;
    }
    JsonDocument json(json_memory());
    json_form::keypad2_config(this->keypad_config_, json.to<JsonObject>());
    this->publish_json_("/keypad/configJson", json);
  };
  return op;
}

// The settings outside the configuration topics, as entities. The activity log switch is a
// topic of its own, logEnabled, written through logEnabledAction. Those of a Keypad 2 are read
// from keypad/configJson and written through keypad/configAction; the numbers have no names
// in the protocol.
std::vector<NukiHubComponent::DiscoverySetting> NukiHubComponent::extra_settings() const {
  return {
      {"", "Activity log enabled", false, 0, 0, {}, "activity_log_enabled", "/logEnabled", "/logEnabledAction", 0, true, "mdi:history"},
      {"ledBrightness", "Keypad LED brightness", false, 0, 5, {}, "keypad_led_brightness", "/keypad/configJson", "/keypad/configAction", NEEDS_KEYPAD, true, "mdi:brightness-6"},
      {"batteryType", "Keypad battery type", false, 0, 2, {}, "keypad_battery_type", "/keypad/configJson", "/keypad/configAction", NEEDS_KEYPAD, false, "mdi:battery-sync"},
      {"buttonMode", "Keypad button mode", false, 0, 1, {}, "keypad_button_mode", "/keypad/configJson", "/keypad/configAction", NEEDS_KEYPAD, false, "mdi:gesture-tap-button"},
      {"lockAction", "Keypad lock action", false, 0, 4, {}, "keypad_lock_action", "/keypad/configJson", "/keypad/configAction", NEEDS_KEYPAD, false, "mdi:lock-open-variant"},
      {"theftDetection", "Keypad theft detection", false, 0, 0, {}, "keypad_theft_detection", "/keypad/configJson", "/keypad/configAction", NEEDS_KEYPAD, true, "mdi:shield-lock"},
  };
}

// {"ledBrightness": 3}: any of ledBrightness, batteryType, buttonMode and lockAction, as a
// number or as text. The device takes all four at once, so the ones not named are written as
// they were just read. A Smart Lock whose keypad settings carry theftDetection also takes
// theftDetection, nfcMode and nfcPollingInterval, and then gets all seven with every change.
void NukiHubComponent::handle_keypad_config_action_(const std::string &payload) {
  const std::string request_id = util::request_id(payload);
  const uint32_t received_at = millis();
  auto answer = [this, &request_id, received_at](const char *text) {
    this->answer_on_("/keypad/configCommandResult", "/keypad/configResult", request_id, "", text, false, received_at);
  };

  if (!this->keypad_control_) {
    answer("accessDenied");
    return;
  }
  JsonDocument json(json_memory());
  if (deserializeJson(json, payload) || !json.is<JsonObjectConst>()) {
    answer("invalidJson");
    return;
  }
  static const size_t SETTINGS = 7;
  // The first four are the settings every Keypad 2 has
  static const size_t BASIC = 4;
  struct Write {
    // -1: not named in the command
    int16_t values[SETTINGS] = {-1, -1, -1, -1, -1, -1, -1};
    bool extended = false;
    uint8_t stage = 0;
    Keypad2Config current{};
    NewKeypad2ConfigExtended wanted{};
    const char *verdict = nullptr;
  };
  auto write = std::make_shared<Write>();
  static const char *const KEYS[SETTINGS] = {"ledBrightness", "batteryType",        "buttonMode",    "lockAction",
                                             "nfcMode",       "nfcPollingInterval", "theftDetection"};
  static const uint8_t HIGHEST[SETTINGS] = {5, 255, 1, 4, 255, 255, 1};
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
    write->extended = write->extended || i >= BASIC;
  }
  if (!this->is_paired()) {
    answer("notPaired");
    return;
  }
  if (!this->pin_valid_) {
    answer(this->security_pin_ == 0 ? "noPinSet" : (this->pin_checked_ ? "noValidPinSet" : "configNotReady"));
    return;
  }
  if (!this->has_keypad()) {
    answer(this->config_valid() ? "noKeypadConfig" : "configNotReady");
    return;
  }

  Operation op;
  op.name = "change keypad settings";
  op.step = [this, write] {
    if (write->stage == 0) {
      CmdResult result = this->ble()->request_keypad2_config(&write->current);
      if (result == CmdResult::Failed) {
        write->verdict = "noKeypadConfig";
      }
      if (result != CmdResult::Success) {
        return result;
      }
      // The three newer settings exist on a Smart Lock that reports them, nowhere else
      const bool reported = strcmp(this->kind(), "lock") == 0 && write->current.theftDetection != 255;
      if (write->extended && !reported) {
        write->verdict = "notSupported";
        return CmdResult::Failed;
      }
      uint8_t *const wanted[SETTINGS] = {&write->wanted.basic.ledBrightness, &write->wanted.basic.batteryType,
                                         &write->wanted.basic.buttonMode,    &write->wanted.basic.lockAction,
                                         &write->wanted.nfcMode,             &write->wanted.nfcPollingInterval,
                                         &write->wanted.theftDetection};
      const uint8_t current[SETTINGS] = {write->current.ledBrightness, write->current.batteryType,
                                         write->current.buttonMode,    write->current.lockAction,
                                         write->current.nfcMode,       write->current.nfcPollingInterval,
                                         write->current.theftDetection};
      for (size_t i = 0; i < (reported ? SETTINGS : BASIC); i++) {
        *wanted[i] = write->values[i] >= 0 ? (uint8_t) write->values[i] : current[i];
        if (*wanted[i] > HIGHEST[i]) {
          // A value the device itself reported and would not take back
          write->verdict = "invalidValue";
          return CmdResult::Failed;
        }
      }
      write->stage = reported ? 2 : 1;
      return CmdResult::Working;
    }
    return write->stage == 2 ? this->ble()->set_keypad2_config(write->wanted)
                             : this->ble()->set_keypad2_config(write->wanted.basic);
  };
  op.done = [this, write, request_id, received_at](CmdResult result) {
    ESP_LOGI(TAG, "%s keypad settings change: %s", this->kind(),
             write->verdict != nullptr ? write->verdict : result_to_string(result));
    this->answer_on_("/keypad/configCommandResult", "/keypad/configResult", request_id, "",
                     write->verdict != nullptr ? write->verdict : result_to_string(result),
                     write->verdict == nullptr && result == CmdResult::Failed, received_at);
    if (result == CmdResult::Success) {
      this->want_keypad_config_ = true;
    }
  };
  this->enqueue(std::move(op));
}

// --------------------------------------------------------------------------------------------
// Keypad 2: renaming and removing a fingerprint (the list is read in nuki_hub.cpp)
// --------------------------------------------------------------------------------------------

// {"action":"update","fingerprintId":"<64 hex digits>","name":"..."} or
// {"action":"delete","fingerprintId":"..."}. A new fingerprint can only be enrolled at the keypad.
void NukiHubComponent::handle_fingerprint_action_(const std::string &payload) {
  const std::string request_id = util::request_id(payload);
  const uint32_t received_at = millis();
  std::string action;
  auto answer = [this, &request_id, &action, received_at](const char *text) {
    this->answer_on_("/keypad/fingerprintCommandResult", "/keypad/fingerprintResult", request_id, action, text, false,
                     received_at);
  };

  if (!this->keypad_control_) {
    answer("accessDenied");
    return;
  }
  JsonDocument json(json_memory());
  if (deserializeJson(json, payload) || !json.is<JsonObjectConst>()) {
    answer("invalidJson");
    return;
  }
  action = json["action"] | "";
  struct Change {
    uint8_t id[32] = {0};
    uint8_t name[20] = {0};
  };
  auto change = std::make_shared<Change>();
  if (!json_form::fingerprint_id_from_hex(json["fingerprintId"] | "", change->id)) {
    answer("noValidFingerprintIdSet");
    return;
  }
  const bool remove = action == "delete";
  if (action == "update") {
    const char *name = json["name"] | "";
    if (name[0] == 0 || strlen(name) > sizeof(change->name)) {
      answer("noValidNameSet");
      return;
    }
    memcpy(change->name, name, strlen(name));
  } else if (!remove) {
    answer("invalidAction");
    return;
  }
  if (!this->is_paired()) {
    answer("notPaired");
    return;
  }
  if (!this->pin_valid_) {
    answer(this->security_pin_ == 0 ? "noPinSet" : (this->pin_checked_ ? "noValidPinSet" : "configNotReady"));
    return;
  }
  if (!this->has_keypad()) {
    answer(this->config_valid() ? "keypadNotAvailable" : "configNotReady");
    return;
  }

  Operation op;
  op.name = remove ? "delete fingerprint" : "rename fingerprint";
  op.step = [this, change, remove] {
    return remove ? this->ble()->delete_fingerprint_entry(change->id)
                  : this->ble()->update_fingerprint_entry(change->id, change->name);
  };
  op.done = [this, request_id, action, received_at](CmdResult result) {
    ESP_LOGI(TAG, "%s fingerprint %s: %s", this->kind(), action.c_str(), result_to_string(result));
    this->answer_on_("/keypad/fingerprintCommandResult", "/keypad/fingerprintResult", request_id, action,
                     result_to_string(result), result == CmdResult::Failed, received_at);
    if (result == CmdResult::Success) {
      this->want_fingerprints_ = true;
    }
  };
  this->enqueue(std::move(op));
}

}  // namespace esphome::nuki_hub
