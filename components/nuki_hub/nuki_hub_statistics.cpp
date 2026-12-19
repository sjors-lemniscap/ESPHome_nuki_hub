#include "nuki_hub_lock.h"

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <cstdio>

namespace esphome::nuki_hub {

static const char *const TAG = "nuki_hub.statistics";

// --------------------------------------------------------------------------------------------
// The JSON forms, as Nuki Hub publishes them
// --------------------------------------------------------------------------------------------

namespace json_form {

static void date_only(char *out, int year, int month, int day) {
  snprintf(out, 11, "%04u-%02u-%02u", (unsigned) year % 10000, (unsigned) month % 100, (unsigned) day % 100);
}

void general_statistics(const GeneralStatistics &stats, JsonObject json) {
  char dt[20];
  json["version"] = stats.version;
  date_only(dt, stats.firstCalibrationYear, stats.firstCalibrationMonth, stats.firstCalibrationDay);
  json["firstCalibration"] = dt;
  json["calibrationCount"] = stats.calibrationCount;
  json["lockActionCount"] = stats.lockActionCount;
  json["unlatchCount"] = stats.unlatchCount;
  util::date_time(dt, stats.lastRebootDateYear, stats.lastRebootDateMonth, stats.lastRebootDateDay,
                  stats.lastRebootDateHour, stats.lastRebootDateMinute, stats.lastRebootDateSecond);
  json["lastReboot"] = dt;
  util::date_time(dt, stats.lastChargeDateYear, stats.lastChargeDateMonth, stats.lastChargeDateDay,
                  stats.lastChargeDateHour, stats.lastChargeDateMinute, stats.lastChargeDateSecond);
  json["lastCharge"] = dt;
  json["initialBatteryVoltage"] = stats.initialBatteryVoltage / 1000.0;
  json["actionsDuringBatteryCycle"] = stats.numActionsDuringBatteryCycle;
  json["unexpectedReboots"] = stats.numUnexpectedReboots;
}

}  // namespace json_form

// --------------------------------------------------------------------------------------------
// Smart Lock: its lifetime counters
// --------------------------------------------------------------------------------------------

Operation NukiHubLock::make_general_statistics_operation() {
  Operation op;
  if (!this->general_statistics_supported_) {
    return op;
  }
  op.name = "query lock general statistics";
  op.retry = false;
  op.step = [this] { return this->nuki_lock_.request_general_statistics(&this->general_statistics_); };
  op.done = [this](CmdResult result) {
    if (result == CmdResult::Failed) {
      ESP_LOGI(TAG, "The lock has no general statistics, not asking again until the restart");
      this->general_statistics_supported_ = false;
    }
    if (result != CmdResult::Success) {
      return;
    }
    JsonDocument json(json_memory());
    json_form::general_statistics(this->general_statistics_, json.to<JsonObject>());
    this->publish_json_("/statistics/generalJson", json);
  };
  return op;
}

}  // namespace esphome::nuki_hub
