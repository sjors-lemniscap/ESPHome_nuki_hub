#include "nuki_hub.h"

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <cstdio>
#include <cstring>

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

}  // namespace esphome::nuki_hub
