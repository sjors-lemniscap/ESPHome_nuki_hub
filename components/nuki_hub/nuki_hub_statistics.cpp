#include "nuki_hub_lock.h"

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <cstdio>
#include <vector>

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

void daily_statistics(const DailyStatistics &stats, JsonObject json) {
  char date[11];
  date_only(date, stats.dateYear, stats.dateMonth, stats.dateDay);
  json["date"] = date;
  json["successfulLockActions"] = stats.countSuccessfulLockActions;
  json["erroneousLockActions"] = stats.countErroneousLockActions;
  json["avgCurrentLock"] = stats.avgCurrentConsumptionLock;
  json["maxCurrentLock"] = stats.maxCurrentConsumptionLock;
  json["batteryMinStartVoltageLock"] = stats.batteryMinStartVoltageLock / 1000.0;
  json["successfulUnlatchActions"] = stats.countSuccessfulUnlatchActions;
  json["erroneousUnlatchActions"] = stats.countErroneousUnlatchActions;
  json["avgCurrentUnlatch"] = stats.avgCurrentConsumptionUnlatch;
  json["maxCurrentUnlatch"] = stats.maxCurrentConsumptionUnlatch;
  json["batteryMinStartVoltageUnlatch"] = stats.batteryMinStartVoltageUnlatch / 1000.0;
  json["incomingCommands"] = stats.incomingCommands;
  json["outgoingCommands"] = stats.outgoingCommands;
  json["maxTemperature"] = (int8_t) stats.maxTemperature;
  json["minTemperature"] = (int8_t) stats.minTemperature;
  json["avgTemperature"] = (int8_t) stats.avgTemperature;
  json["doorSensorStatusChanges"] = stats.numDoorSensorStatusChanges;
  json["maxBatteryPercentage"] = stats.maxBatteryPercentage;
  json["minBatteryPercentage"] = stats.minBatteryPercentage;
  json["idleTime"] = stats.idleTime;
  json["connectionTime"] = stats.connectionTime;
  json["actionTime"] = stats.actionTime;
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

// --------------------------------------------------------------------------------------------
// Smart Lock: its statistics of the last days
// --------------------------------------------------------------------------------------------

Operation NukiHubLock::make_daily_statistics_operation() {
  Operation op;
  if (!this->daily_statistics_supported_) {
    return op;
  }
  op.name = "query lock daily statistics";
  op.retry = false;
  this->list_settling_ = false;
  // One record per day follows the request, their number is not announced
  op.step = [this] {
    CmdResult result = this->list_settling_ ? CmdResult::Success : this->nuki_lock_.retrieve_daily_statistics();
    if (result == CmdResult::Working) {
      return result;
    }
    return this->settle_list_(result, this->nuki_lock_.get_daily_statistics_list_size());
  };
  op.done = [this](CmdResult result) {
    this->list_settling_ = false;
    if (result == CmdResult::Failed) {
      ESP_LOGI(TAG, "The lock has no daily statistics, not asking again until the restart");
      this->daily_statistics_supported_ = false;
    }
    if (result != CmdResult::Success) {
      return;
    }
    std::vector<DailyStatistics> days;
    this->nuki_lock_.get_daily_statistics(&days);
    if (days.empty()) {
      return;
    }
    JsonDocument doc(json_memory());
    JsonArray list = doc.to<JsonArray>();
    for (const auto &day : days) {
      json_form::daily_statistics(day, list.add<JsonObject>());
    }
    this->publish_json_("/statistics/dailyJson", doc);
  };
  return op;
}

}  // namespace esphome::nuki_hub
