#include "nuki_lock_protocol_utils.h"
#include "nuki_lock_protocol.h"
#include "nuki_ble_utils.h"

#include <vector>
#include <cstddef>
#include <cstdint>
#include <algorithm>
#include <cstring>
#include <string>

#include "esphome/core/log.h"

namespace esphome::nuki_hub {

static const char *const TAG = "NukiBle.NukiLock";

NukiLock::NukiLock(const std::string& device_name, const uint32_t device_id)
  : NukiBle(device_name,
            device_id,
            keyturnerPairingServiceUUID,
            keyturnerPairingServiceUltraUUID,
            keyturnerServiceUUID,
            keyturnerGdioUUID,
            keyturnerGdioUltraUUID,
            keyturnerUserDataUUID,
            device_name) {
    this->error_code_ = (uint8_t)ErrorCode::ERROR_UNKNOWN;
}

CmdResult NukiLock::lock_action(const LockAction lock_action, const uint32_t nukiAppId, const uint8_t flags, const char* nameSuffix, const uint8_t nameSuffixLen) {
  NukiAction action{};
  unsigned char payload[sizeof(LockAction) + 4 + 1 + 20] = {0};
  memcpy(payload, &lock_action, sizeof(LockAction));
  memcpy(&payload[sizeof(LockAction)], &nukiAppId, 4);
  memcpy(&payload[sizeof(LockAction) + 4], &flags, 1);
  uint8_t payloadLen = 0;
  if (nameSuffix) {
    //If nameSuffixLen is between 1 & 18, use it, else use 19 (keep 1 for ending '\0')
    uint8_t len = nameSuffixLen>0 && nameSuffixLen<19 ? nameSuffixLen : 19;
    strncpy((char*)&payload[sizeof(LockAction) + 4 + 1], nameSuffix, len);
    payload[sizeof(LockAction) + 4 + 1 + len] = '\0'; //In any case, add '\0' at end of string
    payloadLen = sizeof(LockAction) + 4 + 1 + 20;
  } else {
    payloadLen = sizeof(LockAction) + 4 + 1;
  }

  action.cmdType = CommandType::CommandWithChallengeAndAccept;
  action.command = Command::LockAction;
  memcpy(action.payload, &payload, payloadLen);
  action.payloadLen = payloadLen;

  return this->execute_action(action);
}

CmdResult NukiLock::keypad_action(KeypadActionSource source, uint32_t code, KeypadAction keypad_action) {
  NukiAction action{};
  unsigned char payload[6] = {(unsigned char)source};
  memcpy(&payload[1], &code, sizeof(code));
  memcpy(&payload[1+sizeof(code)], &keypad_action, sizeof(KeypadAction));
  uint8_t payloadLen = 6;

  action.cmdType = CommandType::CommandWithChallengeAndAccept;
  action.command = Command::KeypadAction;
  memcpy(action.payload, &payload, payloadLen);
  action.payloadLen = payloadLen;

  return this->execute_action(action);
}

CmdResult NukiLock::request_key_turner_state(KeyTurnerState* retrievedKeyTurnerState) {
  NukiAction action{};
  uint16_t payload = (uint16_t)Command::KeyturnerStates;

  action.cmdType = CommandType::Command;
  action.command = Command::RequestData;
  memcpy(&action.payload[0], &payload, sizeof(payload));
  action.payloadLen = sizeof(payload);

  CmdResult result = this->execute_action(action);
  if (result == CmdResult::Success) {
    // print_buffer((uint8_t*)&retrievedKeyTurnerState, sizeof(retrievedKeyTurnerState), false, "retrieved Keyturner state", debug_nuki_hex_data);
    memcpy(retrievedKeyTurnerState, &this->key_turner_state_, sizeof(KeyTurnerState));
  }
  return result;
}

void NukiLock::retrieve_key_tuner_state(KeyTurnerState* retrievedKeyTurnerState) {
  memcpy(retrievedKeyTurnerState, &this->key_turner_state_, sizeof(KeyTurnerState));
}

bool NukiLock::take_pushed_key_turner_state(KeyTurnerState* retrievedKeyTurnerState) {
  if (!this->key_turner_state_pushed_) {
    return false;
  }
  this->key_turner_state_pushed_ = false;
  memcpy(retrievedKeyTurnerState, &this->key_turner_state_, sizeof(KeyTurnerState));
  return true;
}

CmdResult NukiLock::request_battery_report(BatteryReport* retrievedBatteryReport) {
  NukiAction action{};
  uint16_t payload = (uint16_t)Command::BatteryReport;

  action.cmdType = CommandType::Command;
  action.command = Command::RequestData;
  memcpy(&action.payload[0], &payload, sizeof(payload));
  action.payloadLen = sizeof(payload);

  CmdResult result = this->execute_action(action);
  if (result == CmdResult::Success) {
    memcpy(retrievedBatteryReport, &this->battery_report_, sizeof(this->battery_report_));
  }
  return result;
}

CmdResult NukiLock::report_door_sensor_state(const bool door_open) {
  NukiAction action{};
  // 0x0092 door-sensor state report: [deviceState=0x10 (sensor active)][0x00]
  // [doorFlag: 0x00=closed, >=0x01=open][0x00]. The challenge state machine appends
  // the 32-byte nonce after the payload and sends no PIN.
  unsigned char payload[4] = {0x10, 0x00, static_cast<unsigned char>(door_open ? 0x01 : 0x00), 0x00};
  action.cmdType = CommandType::CommandWithChallenge;
  action.command = Command::DoorSensorReport;
  memcpy(action.payload, payload, sizeof(payload));
  action.payloadLen = sizeof(payload);
  return this->execute_action(action);
}

CmdResult NukiLock::request_config(Config* retrievedConfig) {
  NukiAction action{};
  action.cmdType = CommandType::CommandWithChallenge;
  action.command = Command::RequestConfig;

  CmdResult result = this->execute_action(action);
  if (result == CmdResult::Success) {
    memcpy(retrievedConfig, &this->config_, sizeof(Config));
  }
  return result;
}

CmdResult NukiLock::request_advanced_config(AdvancedConfig* retrievedAdvancedConfig) {
  NukiAction action{};
  action.cmdType = CommandType::CommandWithChallenge;
  action.command = Command::RequestAdvancedConfig;

  CmdResult result = this->execute_action(action);
  if (result == CmdResult::Success) {
    memcpy(retrievedAdvancedConfig, &this->advanced_config_, sizeof(AdvancedConfig));
  }
  return result;
}

//basic config change methods
CmdResult NukiLock::set_name(const std::string& name) {
  if (name.length() > 32) {
    ESP_LOGW(TAG, "set_name, too long (max32)");
    return CmdResult::Failed;
  }

  Config* config;
  CmdResult result = this->begin_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  memset(config->name, 0, sizeof(config->name));
  memcpy(config->name, name.c_str(), name.length());
  return this->commit_config_write();
}

CmdResult NukiLock::set_latitude(const float degrees) {
  Config* config;
  CmdResult result = this->begin_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->latitude = degrees;
  return this->commit_config_write();
}

CmdResult NukiLock::set_longitude(const float degrees) {
  Config* config;
  CmdResult result = this->begin_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->longitude = degrees;
  return this->commit_config_write();
}

CmdResult NukiLock::enable_auto_unlatch(const bool enable) {
  Config* config;
  CmdResult result = this->begin_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->autoUnlatch = enable;
  return this->commit_config_write();
}

CmdResult NukiLock::set_fob_action(const uint8_t fobActionNr, const uint8_t fobAction) {
  Config* config;
  CmdResult result = this->begin_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  switch (fobActionNr) {
    case 1:
      config->fobAction1 = fobAction;
      break;
    case 2:
      config->fobAction2 = fobAction;
      break;
    case 3:
      config->fobAction3 = fobAction;
      break;
    default:
      // Invalid fobActionNr - abandon the fetched config rather than leaving it pending,
      // since this call never reaches commit_config_write() to do that itself.
      this->config_write_pending_ = false;
      return CmdResult::Error;
  }
  return this->commit_config_write();
}

CmdResult NukiLock::retrieve_internal_log_entries(const uint32_t startIndex, const uint16_t count, const uint8_t sortOrder, bool const totalCount) {
  NukiAction action;
  unsigned char payload[8] = {0};
  memcpy(payload, &startIndex, 4);
  memcpy(&payload[4], &count, 2);
  memcpy(&payload[6], &sortOrder, 1);
  memcpy(&payload[7], &totalCount, 1);

  action.cmdType = CommandType::CommandWithChallengeAndPin;
  action.command = Command::RequestInternalLogEntries;
  memcpy(action.payload, &payload, sizeof(payload));
  action.payloadLen = sizeof(payload);

  this->list_of_internal_log_entries_.clear();

  return this->execute_action(action);
}

CmdResult NukiLock::enable_dst(const bool enable) {
  Config* config;
  CmdResult result = this->begin_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->dstMode = enable;
  return this->commit_config_write();
}

CmdResult NukiLock::set_time_zone_offset(const int16_t minutes) {
  Config* config;
  CmdResult result = this->begin_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->timeZoneOffset = minutes;
  return this->commit_config_write();
}

CmdResult NukiLock::set_time_zone_id(const TimeZoneId timeZoneId) {
  Config* config;
  CmdResult result = this->begin_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->timeZoneId = timeZoneId;
  return this->commit_config_write();
}

CmdResult NukiLock::enable_button(const bool enable) {
  Config* config;
  CmdResult result = this->begin_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->buttonEnabled = enable;
  return this->commit_config_write();
}

//advanced config change methods
CmdResult NukiLock::set_unlocked_position_offset_degrees(const int16_t degrees) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->unlockedPositionOffsetDegrees = degrees;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::set_locked_position_offset_degrees(const int16_t degrees) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->lockedPositionOffsetDegrees = degrees;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::set_single_locked_position_offset_degrees(const int16_t degrees) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->singleLockedPositionOffsetDegrees = degrees;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::set_unlocked_to_locked_transition_offset_degrees(const int16_t degrees) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->unlockedToLockedTransitionOffsetDegrees = degrees;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::set_lock_ngo_timeout(const uint8_t timeout) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->lockNgoTimeout = timeout;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::enable_detached_cylinder(const bool enable) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->detachedCylinder = enable;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::set_unlatch_duration(const uint8_t duration) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->unlatchDuration = duration;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::set_auto_lock_time_out(const uint8_t timeout) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->autoLockTimeOut = timeout;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::enable_night_mode(const bool enable) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->nightModeEnabled = enable;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::set_night_mode_start_time(unsigned char starttime[2]) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->nightModeStartTime[0] = starttime[0];
  config->nightModeStartTime[1] = starttime[1];    
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::set_night_mode_end_time(unsigned char endtime[2]) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->nightModeEndTime[0] = endtime[0];
  config->nightModeEndTime[1] = endtime[1];    
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::enable_night_mode_auto_lock(const bool enable) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->nightModeAutoLockEnabled = enable;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::disable_night_mode_auto_unlock(const bool disable) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->nightModeAutoUnlockDisabled = disable;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::enable_night_mode_immediate_lock_on_start(const bool enable) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->nightModeImmediateLockOnStart = enable;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::set_single_button_press_action(const ButtonPressAction action) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->singleButtonPressAction = action;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::set_double_button_press_action(const ButtonPressAction action) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->doubleButtonPressAction = action;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::set_battery_type(const BatteryType type) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->batteryType = type;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::enable_auto_battery_type_detection(const bool enable) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->automaticBatteryTypeDetection = enable;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::disable_auto_unlock(const bool disable) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->autoUnLockDisabled = disable;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::enable_auto_lock(const bool enable) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->autoLockEnabled = enable;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::enable_immediate_auto_lock(const bool enable) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->immediateAutoLockEnabled = enable;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::enable_auto_update(const bool enable) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->autoUpdateEnabled = enable;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::set_motor_speed(const MotorSpeed speed) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->motorSpeed = speed;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::enable_slow_speed_during_night_mode(const bool enable) {
  AdvancedConfig* config;
  CmdResult result = this->begin_advanced_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->enable_slow_speed_during_night_mode = enable;
  return this->commit_advanced_config_write();
}

CmdResult NukiLock::enable_pairing(const bool enable) {
  Config* config;
  CmdResult result = this->begin_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->pairing_enabled = enable;
  return this->commit_config_write();
}

bool NukiLock::pairing_enabled() {
  Config config;
  CmdResult result = this->request_config(&config);
  if (result == CmdResult::Success) {
    return config.pairing_enabled;
  }
  return false;
}

CmdResult NukiLock::enable_led_flash(const bool enable) {
  Config* config;
  CmdResult result = this->begin_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->ledEnabled = enable;
  return this->commit_config_write();
}

CmdResult NukiLock::set_led_brightness(const uint8_t level) {
  //level is from 0 (off) to 5(max)
  Config* config;
  CmdResult result = this->begin_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->ledBrightness = level > 5 ? 5 : level;
  return this->commit_config_write();
}

CmdResult NukiLock::enable_single_lock(const bool enable) {
  Config* config;
  CmdResult result = this->begin_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->singleLock = enable;
  return this->commit_config_write();
}

CmdResult NukiLock::set_advertising_mode(const AdvertisingMode mode) {
  Config* config;
  CmdResult result = this->begin_config_write(&config);
  if (result != CmdResult::Success) {
    return result;
  }
  config->advertisingMode = mode;
  return this->commit_config_write();
}

CmdResult NukiLock::scan_wifi(uint8_t scanDurationSeconds) {
  NukiAction action;
  unsigned char payload[1] = {0};
  memcpy(payload, &scanDurationSeconds, 1);

  action.cmdType = CommandType::CommandWithChallengeAndPin;
  action.command = Command::ScanWifi;
  memcpy(action.payload, &payload, sizeof(payload));
  action.payloadLen = sizeof(payload);

  // Called once per tick until done: clear the list when the request starts only, entries
  // can arrive before the tick that reports success
  if (!this->wifi_scan_request_started_) {
    this->list_of_wifi_scan_entries_.clear();
    this->wifi_scan_request_started_ = true;
  }

  CmdResult result = this->execute_action(action);
  if (result != CmdResult::Working) {
    this->wifi_scan_request_started_ = false;
  }
  return result;
}

CmdResult NukiLock::request_network_record_(Command request) {
  NukiAction action{};

  action.cmdType = CommandType::CommandWithChallengeAndPin;
  action.command = request;
  action.payloadLen = 0;

  // Called once per tick until done: the mark of the record is cleared when the request starts only
  if (this->network_request_ != request) {
    this->network_record_received_ = false;
    this->network_request_ = request;
  }

  CmdResult result = this->execute_action(action);
  if (result != CmdResult::Working) {
    this->network_request_ = Command::Empty;
  }
  if (result == CmdResult::Success && !this->network_record_received_) {
    // A lock without that completes the command without sending any data
    return CmdResult::Failed;
  }
  return result;
}

CmdResult NukiLock::request_wifi_config(WifiConfig* retrievedWifiConfig) {
  CmdResult result = this->request_network_record_(Command::ReadWifiConfig);
  if (result == CmdResult::Success) {
    memcpy(retrievedWifiConfig, &this->wifi_config_, sizeof(WifiConfig));
  }
  return result;
}

CmdResult NukiLock::set_wifi_config(bool enabled, uint16_t expertSettings) {
  NukiAction action{};

  action.cmdType = CommandType::CommandWithChallengeAndPin;
  action.command = Command::SetWifiConfig;
  action.payload[0] = enabled ? 1 : 0;
  memcpy(&action.payload[1], &expertSettings, 2);
  action.payloadLen = 3;

  return this->execute_action(action);
}

CmdResult NukiLock::connect_wifi(const NewWifiConnection &newWifiConnection) {
  NukiAction action{};

  action.cmdType = CommandType::CommandWithChallengeAndPin;
  action.command = Command::ConnectWifi;
  memcpy(action.payload, &newWifiConnection, sizeof(NewWifiConnection));
  action.payloadLen = sizeof(NewWifiConnection);

  this->hush_(true);
  CmdResult result = this->execute_action(action);
  if (result != CmdResult::Working) {
    this->hush_(false);
  }
  wipe(action.payload, sizeof(action.payload));
  return result;
}

CmdResult NukiLock::request_mqtt_config(MqttConfig* retrievedMqttConfig) {
  CmdResult result = this->request_network_record_(Command::RequestMqttConfig);
  if (result == CmdResult::Success) {
    memcpy(retrievedMqttConfig, &this->mqtt_config_, sizeof(MqttConfig));
  }
  return result;
}

CmdResult NukiLock::request_mqtt_config_for_migration(MqttConfigForMigration* retrievedMqttConfig) {
  this->hush_(true);
  CmdResult result = this->request_network_record_(Command::RequestMqttConfigForMigration);
  if (result != CmdResult::Working) {
    this->hush_(false);
    if (result == CmdResult::Success) {
      memcpy(retrievedMqttConfig, &this->mqtt_config_for_migration_, sizeof(MqttConfigForMigration));
    }
    // It holds the password: not kept here, whatever became of the request
    wipe(&this->mqtt_config_for_migration_, sizeof(this->mqtt_config_for_migration_));
  }
  return result;
}

CmdResult NukiLock::set_mqtt_config(const NewMqttConfig &newMqttConfig) {
  NukiAction action{};

  action.cmdType = CommandType::CommandWithChallengeAndPin;
  action.command = Command::SetMqttConfig;
  memcpy(action.payload, &newMqttConfig, sizeof(NewMqttConfig));
  action.payloadLen = sizeof(NewMqttConfig);

  this->hush_(true);
  CmdResult result = this->execute_action(action);
  if (result != CmdResult::Working) {
    this->hush_(false);
  }
  wipe(action.payload, sizeof(action.payload));
  return result;
}

void NukiLock::get_wifi_scan_entries(std::vector<WifiScanEntry>* wifiScanEntries) {
  wifiScanEntries->clear();
  for (const auto &entry : this->list_of_wifi_scan_entries_) {
    wifiScanEntries->push_back(entry);
  }
}

CmdResult NukiLock::add_time_control_entry(NewTimeControlEntry newTimeControlEntry) {
//TODO verify data validity
  NukiAction action{};
  unsigned char payload[sizeof(NewTimeControlEntry)] = {0};
  memcpy(payload, &newTimeControlEntry, sizeof(NewTimeControlEntry));

  action.cmdType = CommandType::CommandWithChallengeAndPin;
  action.command = Command::AddTimeControlEntry;
  memcpy(action.payload, &payload, sizeof(NewTimeControlEntry));
  action.payloadLen = sizeof(NewTimeControlEntry);

  CmdResult result = this->execute_action(action);
  if (result == CmdResult::Success) {
    if (this->debug_nuki_readable_data_) {      
      ESP_LOGD(TAG, "add_time_control_entry, payloadlen: %zu", sizeof(NewTimeControlEntry));
      print_buffer(action.payload, sizeof(NewTimeControlEntry), false, "new time control content: ", this->debug_nuki_hex_data_);
      log_new_time_control_entry(newTimeControlEntry, true);
    }
  }
  return result;
}

CmdResult NukiLock::update_time_control_entry(TimeControlEntry TimeControlEntry) {
  //TODO verify data validity
  NukiAction action{};
  unsigned char payload[sizeof(TimeControlEntry)] = {0};
  memcpy(payload, &TimeControlEntry, sizeof(TimeControlEntry));

  action.cmdType = CommandType::CommandWithChallengeAndPin;
  action.command = Command::UpdateTimeControlEntry;
  memcpy(action.payload, &payload, sizeof(TimeControlEntry));
  action.payloadLen = sizeof(TimeControlEntry);

  CmdResult result = this->execute_action(action);
  if (result == CmdResult::Success) {
    if (this->debug_nuki_readable_data_) {      
      ESP_LOGD(TAG, "add_time_control_entry, payloadlen: %zu", sizeof(TimeControlEntry));
      print_buffer(action.payload, sizeof(TimeControlEntry), false, "updated time control content: ", this->debug_nuki_hex_data_);
      log_time_control_entry(TimeControlEntry, true);
    }
  }
  return result;
}

CmdResult NukiLock::remove_time_control_entry(uint8_t entryId) {
//TODO verify data validity
  NukiAction action{};
  unsigned char payload[1] = {0};
  memcpy(payload, &entryId, 1);

  action.cmdType = CommandType::CommandWithChallengeAndPin;
  action.command = Command::RemoveTimeControlEntry;
  memcpy(action.payload, &payload, 1);
  action.payloadLen = 1;

  return this->execute_action(action);
}

CmdResult NukiLock::request_door_sensor_config(DoorSensorConfig* retrievedDoorSensorConfig) {
  NukiAction action{};

  // The official app reads this with a challenge only, without the PIN
  action.cmdType = CommandType::CommandWithChallenge;
  action.command = Command::RequestDoorSensorConfig;
  action.payloadLen = 0;

  // Called once per tick until done: the mark of the record is cleared when the request starts only
  if (!this->door_sensor_config_request_started_) {
    this->door_sensor_config_received_ = false;
    this->door_sensor_config_request_started_ = true;
  }

  CmdResult result = this->execute_action(action);
  if (result != CmdResult::Working) {
    this->door_sensor_config_request_started_ = false;
  }
  if (result == CmdResult::Success) {
    if (!this->door_sensor_config_received_) {
      return CmdResult::Failed;
    }
    memcpy(retrievedDoorSensorConfig, &this->door_sensor_config_, sizeof(DoorSensorConfig));
  }
  return result;
}

CmdResult NukiLock::set_door_sensor_config(DoorSensorConfig newDoorSensorConfig) {
  const bool with_logging =
      newDoorSensorConfig.doorAjarLoggingEnabled != 255 && newDoorSensorConfig.doorStatusMismatchLoggingEnabled != 255;
  if (newDoorSensorConfig.enabled > 1 ||
      (with_logging && (newDoorSensorConfig.doorAjarLoggingEnabled > 1 ||
                        newDoorSensorConfig.doorStatusMismatchLoggingEnabled > 1))) {
    return CmdResult::Failed;
  }
  NukiAction action{};

  action.cmdType = CommandType::CommandWithChallengeAndPin;
  action.command = Command::SetDoorSensorConfig;
  memcpy(action.payload, &newDoorSensorConfig, sizeof(DoorSensorConfig));
  // Older firmware knows only the first two settings
  action.payloadLen = with_logging ? sizeof(DoorSensorConfig) : 2;

  return this->execute_action(action);
}

CmdResult NukiLock::request_general_statistics(GeneralStatistics* retrievedGeneralStatistics) {
  NukiAction action{};

  action.cmdType = CommandType::CommandWithChallengeAndPin;
  action.command = Command::RequestGeneralStatistics;
  action.payloadLen = 0;

  // Called once per tick until done: the mark of the record is cleared when the request starts only
  if (!this->general_statistics_request_started_) {
    this->general_statistics_received_ = false;
    this->general_statistics_request_started_ = true;
  }

  CmdResult result = this->execute_action(action);
  if (result != CmdResult::Working) {
    this->general_statistics_request_started_ = false;
  }
  if (result == CmdResult::Success) {
    if (!this->general_statistics_received_) {
      return CmdResult::Failed;
    }
    memcpy(retrievedGeneralStatistics, &this->general_statistics_, sizeof(GeneralStatistics));
  }
  return result;
}

CmdResult NukiLock::retrieve_daily_statistics() {
  // Called once per tick until done: clear the list when the request starts only, records
  // can arrive before the tick that reports success
  if (!this->daily_statistics_request_started_) {
    this->list_of_daily_statistics_.clear();
    this->daily_statistics_request_started_ = true;
  }

  CmdResult result = this->request_daily_statistics();
  if (result != CmdResult::Working) {
    this->daily_statistics_request_started_ = false;
  }
  return result;
}

void NukiLock::get_daily_statistics(std::vector<DailyStatistics>* requestedDailyStatistics) {
  requestedDailyStatistics->clear();
  for (const auto &day : this->list_of_daily_statistics_) {
    requestedDailyStatistics->push_back(day);
  }
}

CmdResult NukiLock::retrieve_time_control_entries() {
  NukiAction action{};

  action.cmdType = CommandType::CommandWithChallengeAndPin;
  action.command = Command::RequestTimeControlEntries;
  action.payloadLen = 0;

  // Called once per tick until done: clear the list when the request starts only, entries
  // can arrive before the tick that reports success
  if (!this->time_control_request_started_) {
    this->list_of_time_control_entries_.clear();
    this->time_control_request_started_ = true;
  }

  CmdResult result = this->execute_action(action);
  if (result != CmdResult::Working) {
    this->time_control_request_started_ = false;
  }
  return result;
}

void NukiLock::get_time_control_entries(std::vector<TimeControlEntry>* requestedTimeControlEntries) {
  requestedTimeControlEntries->clear();
  for (const auto &entry : this->list_of_time_control_entries_) {
    requestedTimeControlEntries->push_back(entry);
  }
}

void NukiLock::get_log_entries(std::vector<LogEntry>* requestedLogEntries) {
  requestedLogEntries->clear();

  for (const auto& it : this->list_of_log_entries_) {
    requestedLogEntries->push_back(it);
  }
}

void NukiLock::get_internal_log_entries(std::vector<InternalLogEntry>* requestedInternalLogEntries) {
  requestedInternalLogEntries->clear();

  for (const auto& it : this->list_of_internal_log_entries_) {
    requestedInternalLogEntries->push_back(it);
  }
}

CmdResult NukiLock::retrieve_log_entries(const uint32_t startIndex, const uint16_t count, const uint8_t sortOrder, bool const totalCount) {
  NukiAction action{};
  unsigned char payload[8] = {0};
  memcpy(payload, &startIndex, 4);
  memcpy(&payload[4], &count, 2);
  memcpy(&payload[6], &sortOrder, 1);
  memcpy(&payload[7], &totalCount, 1);

  action.cmdType = CommandType::CommandWithChallengeAndPin;
  action.command = Command::RequestLogEntries;
  memcpy(action.payload, &payload, sizeof(payload));
  action.payloadLen = sizeof(payload);

  // Called once per tick until done: clear the list when the request starts only, entries
  // can arrive before the tick that reports success
  if (!this->log_request_started_) {
    this->list_of_log_entries_.clear();
    this->log_request_started_ = true;
  }

  CmdResult result = this->execute_action(action);
  if (result != CmdResult::Working) {
    this->log_request_started_ = false;
  }
  return result;
}

bool NukiLock::is_battery_critical() {
  if(this->key_turner_state_.criticalBatteryState != 255) {
    return ((this->key_turner_state_.criticalBatteryState & 1) == 1);
  }
  return false;
}

bool NukiLock::is_door_sensor_battery_critical() {
  if(this->key_turner_state_.accessoryBatteryState != 255) {
    if ((this->key_turner_state_.accessoryBatteryState & 4) == 4) {
      return ((this->key_turner_state_.accessoryBatteryState & 12) == 12);
    }
  }
  return false;
}

bool NukiLock::is_battery_charging() {
  if(this->key_turner_state_.criticalBatteryState != 255) {
    return ((this->key_turner_state_.criticalBatteryState & 2) == 2);
  }
  return false;
}

uint8_t NukiLock::get_battery_perc() {
  return (this->key_turner_state_.criticalBatteryState & 0b11111100) >> 1;
}

const ErrorCode NukiLock::get_last_error() const {
  return (ErrorCode)this->error_code_;
}

CmdResult NukiLock::set_config(NewConfig newConfig) {
  NukiAction action{};
  unsigned char payload[sizeof(NewConfig)] = {0};
  memcpy(payload, &newConfig, sizeof(NewConfig));

  action.cmdType = CommandType::CommandWithChallengeAndPin;
  action.command = Command::SetConfig;
  memcpy(action.payload, &payload, sizeof(payload));
  action.payloadLen = sizeof(payload);

  return this->execute_action(action);
}

CmdResult NukiLock::set_from_config(const Config config) {
  NewConfig newConfig;
  this->create_new_config(&config, &newConfig);
  return this->set_config(newConfig);
}

CmdResult NukiLock::set_from_advanced_config(const AdvancedConfig config) {
  NewAdvancedConfig newConfig;
  this->create_new_advanced_config(&config, &newConfig);
  return this->set_advanced_config(newConfig);
}

CmdResult NukiLock::set_advanced_config(NewAdvancedConfig newAdvancedConfig) {
  NukiAction action{};
  action.cmdType = CommandType::CommandWithChallengeAndPin;
  action.command = Command::SetAdvancedConfig;

  if (this->is_lock_ultra()) {
    unsigned char payload[sizeof(NewAdvancedConfig)] = {0};
    memcpy(payload, &newAdvancedConfig, sizeof(NewAdvancedConfig));
    memcpy(action.payload, &payload, sizeof(payload));
    action.payloadLen = sizeof(payload);      
  } else {
    unsigned char payload[sizeof(NewAdvancedConfig) - 2] = {0};
    memcpy(payload, &newAdvancedConfig, sizeof(NewAdvancedConfig) - 2);
    memcpy(action.payload, &payload, sizeof(payload));
    action.payloadLen = sizeof(payload);
  }
  return this->execute_action(action);
}

void NukiLock::create_new_config(const Config* oldConfig, NewConfig* newConfig) {
  memcpy(newConfig->name, oldConfig->name, sizeof(newConfig->name));
  newConfig->latitude = oldConfig->latitude;
  newConfig->longitude = oldConfig->longitude;
  newConfig->autoUnlatch = oldConfig->autoUnlatch;
  newConfig->pairing_enabled = oldConfig->pairing_enabled;
  newConfig->buttonEnabled = oldConfig->buttonEnabled;
  newConfig->ledEnabled = oldConfig->ledEnabled;
  newConfig->ledBrightness = oldConfig->ledBrightness;
  newConfig->timeZoneOffset = oldConfig->timeZoneOffset;
  newConfig->dstMode = oldConfig->dstMode;
  newConfig->fobAction1 = oldConfig->fobAction1;
  newConfig->fobAction2 = oldConfig->fobAction2;
  newConfig->fobAction3 = oldConfig->fobAction3;
  newConfig->singleLock = oldConfig->singleLock;
  newConfig->advertisingMode = oldConfig->advertisingMode;
  newConfig->timeZoneId = oldConfig->timeZoneId;
}

void NukiLock::create_new_advanced_config(const AdvancedConfig* oldConfig, NewAdvancedConfig* newConfig) {
  newConfig->unlockedPositionOffsetDegrees = oldConfig->unlockedPositionOffsetDegrees;
  newConfig->lockedPositionOffsetDegrees = oldConfig->lockedPositionOffsetDegrees;
  newConfig->singleLockedPositionOffsetDegrees = oldConfig->singleLockedPositionOffsetDegrees;
  newConfig->unlockedToLockedTransitionOffsetDegrees = oldConfig->unlockedToLockedTransitionOffsetDegrees;
  newConfig->lockNgoTimeout = oldConfig->lockNgoTimeout;
  newConfig->singleButtonPressAction = oldConfig->singleButtonPressAction;
  newConfig->doubleButtonPressAction = oldConfig->doubleButtonPressAction;
  newConfig->detachedCylinder = oldConfig->detachedCylinder;
  newConfig->batteryType = oldConfig->batteryType;
  newConfig->automaticBatteryTypeDetection = oldConfig->automaticBatteryTypeDetection;
  newConfig->unlatchDuration = oldConfig->unlatchDuration;
  newConfig->autoLockTimeOut = oldConfig->autoLockTimeOut;
  newConfig->autoUnLockDisabled = oldConfig->autoUnLockDisabled;
  newConfig->nightModeEnabled = oldConfig->nightModeEnabled;
  memcpy(newConfig->nightModeStartTime, oldConfig->nightModeStartTime, sizeof(newConfig->nightModeStartTime));
  memcpy(newConfig->nightModeEndTime, oldConfig->nightModeEndTime, sizeof(newConfig->nightModeEndTime));
  newConfig->nightModeAutoLockEnabled = oldConfig->nightModeAutoLockEnabled;
  newConfig->nightModeAutoUnlockDisabled = oldConfig->nightModeAutoUnlockDisabled;
  newConfig->nightModeImmediateLockOnStart = oldConfig->nightModeImmediateLockOnStart;
  newConfig->autoLockEnabled = oldConfig->autoLockEnabled;
  newConfig->immediateAutoLockEnabled = oldConfig->immediateAutoLockEnabled;
  newConfig->autoUpdateEnabled = oldConfig->autoUpdateEnabled;
  newConfig->motorSpeed = oldConfig->motorSpeed;
  newConfig->enable_slow_speed_during_night_mode = oldConfig->enable_slow_speed_during_night_mode;
}

// Read-modify-write helpers shared by every Config-based setter (set_latitude,
// enable_auto_unlatch, set_fob_action, ...). These setters are called repeatedly (once per
// loop() tick) until they return a terminal CmdResult, like every other Nuki command - so
// unlike a one-shot blocking call, the "request current config, then write the modified
// config back" sequence can't just be two unconditional steps in a row: by the time a second
// tick re-invokes the setter, the *previous* tick's request_config() may have already
// succeeded, and re-running it would misattribute the in-flight set_from_config()'s response
// to a phantom new request_config() call, sending the write twice. config_write_pending_
// remembers "config already fetched, just keep advancing the write" across those repeated
// calls, the same way pairing_state_ does for pair_nuki().
//
// If config_ was refreshed (by this or any other request_config(), e.g. the periodic status
// poll) within config_cache_ttl_ms_, that snapshot is reused instead of fetching a fresh one -
// trading a small risk of overwriting a change made elsewhere (Nuki app, another authorized
// device) in that window for fewer BLE round-trips on frequently-changed settings.
// config_cache_ttl_ms_ defaults to 0 (always fetch fresh).
CmdResult NukiLock::begin_config_write(Config** out_config) {
  if (!this->config_write_pending_) {
    bool cache_fresh = this->config_cache_ttl_ms_ > 0 && this->config_fetched_at_ms_ >= 0 &&
        (esp_timer_get_time() / 1000) - this->config_fetched_at_ms_ < this->config_cache_ttl_ms_;
    if (cache_fresh) {
      this->config_write_buffer_ = this->config_;
    } else {
      CmdResult result = this->request_config(&this->config_write_buffer_);
      if (result != CmdResult::Success) {
        return result;  // Working: keep waiting; anything else: propagate the failure as-is
      }
    }
    this->config_write_pending_ = true;
  }
  *out_config = &this->config_write_buffer_;
  return CmdResult::Success;
}

CmdResult NukiLock::commit_config_write() {
  CmdResult result = this->set_from_config(this->config_write_buffer_);
  if (result != CmdResult::Working) {
    this->config_write_pending_ = false;
    if (result == CmdResult::Success) {
      // The next write within the cache TTL starts from config_, so it has to include this
      // change, or that write would send the old value again
      this->config_ = this->config_write_buffer_;
    } else {
      // The lock may or may not have applied it: fetch it again for the next write
      this->config_fetched_at_ms_ = -1;
    }
  }
  return result;
}

CmdResult NukiLock::begin_advanced_config_write(AdvancedConfig** out_config) {
  if (!this->advanced_config_write_pending_) {
    bool cache_fresh = this->config_cache_ttl_ms_ > 0 && this->advanced_config_fetched_at_ms_ >= 0 &&
        (esp_timer_get_time() / 1000) - this->advanced_config_fetched_at_ms_ < this->config_cache_ttl_ms_;
    if (cache_fresh) {
      this->advanced_config_write_buffer_ = this->advanced_config_;
    } else {
      CmdResult result = this->request_advanced_config(&this->advanced_config_write_buffer_);
      if (result != CmdResult::Success) {
        return result;
      }
    }
    this->advanced_config_write_pending_ = true;
  }
  *out_config = &this->advanced_config_write_buffer_;
  return CmdResult::Success;
}

CmdResult NukiLock::commit_advanced_config_write() {
  CmdResult result = this->set_from_advanced_config(this->advanced_config_write_buffer_);
  if (result != CmdResult::Working) {
    this->advanced_config_write_pending_ = false;
    if (result == CmdResult::Success) {
      // See commit_config_write()
      this->advanced_config_ = this->advanced_config_write_buffer_;
    } else {
      this->advanced_config_fetched_at_ms_ = -1;
    }
  }
  return result;
}

void NukiLock::handle_return_message(Command returnCode, unsigned char* data, uint16_t dataLen) {
  this->extend_disconnect_timeout();

  switch (returnCode) {
    case Command::KeyturnerStates : {
      print_buffer((uint8_t*)data, dataLen, false, "keyturnerStates", this->debug_nuki_hex_data_);
      memcpy(&this->key_turner_state_, data, std::min<size_t>(dataLen, sizeof(this->key_turner_state_)));
      this->key_turner_state_pushed_ = true;
      if (this->debug_nuki_readable_data_) {
        log_keyturner_state(this->key_turner_state_, true);
      }
      break;
    }
    case Command::BatteryReport : {
      print_buffer((uint8_t*)data, dataLen, false, "battery_report", this->debug_nuki_hex_data_);
      memcpy(&this->battery_report_, data, std::min<size_t>(dataLen, sizeof(this->battery_report_)));
      if (this->debug_nuki_readable_data_) {
        log_battery_report(this->battery_report_, true);
      }
      break;
    }
    case Command::Config : {
      memcpy(&this->config_, data, std::min<size_t>(dataLen, sizeof(this->config_)));
      this->config_fetched_at_ms_ = esp_timer_get_time() / 1000;
      if (this->debug_nuki_readable_data_) {
        log_config(this->config_, true);
      }
      print_buffer((uint8_t*)data, dataLen, false, "config", this->debug_nuki_hex_data_);
      break;
    }
    case Command::AdvancedConfig : {
      memcpy(&this->advanced_config_, data, std::min<size_t>(dataLen, sizeof(this->advanced_config_)));
      this->advanced_config_fetched_at_ms_ = esp_timer_get_time() / 1000;
      if (this->debug_nuki_readable_data_) {
        log_advanced_config(this->advanced_config_, true);
      }
      print_buffer((uint8_t*)data, dataLen, false, "advanced_config", this->debug_nuki_hex_data_);
      break;
    }
    case Command::TimeControlEntry : {
      print_buffer((uint8_t*)data, dataLen, false, "timeControlEntry", this->debug_nuki_hex_data_);
      TimeControlEntry timeControlEntry{};
      memcpy(&timeControlEntry, data, std::min<size_t>(dataLen, sizeof(timeControlEntry)));
      this->list_of_time_control_entries_.push_back(timeControlEntry);
      break;
    }
    case Command::LogEntry : {
      print_buffer((uint8_t*)data, dataLen, false, "logEntry", this->debug_nuki_hex_data_);
      LogEntry logEntry{};
      memcpy(&logEntry, data, std::min<size_t>(dataLen, sizeof(logEntry)));
      this->list_of_log_entries_.push_back(logEntry);
      if (this->debug_nuki_readable_data_) {
        log_log_entry(logEntry, true);
      }
      break;
    }
    case Command::InternalLogEntry : {
      print_buffer((uint8_t*)data, dataLen, false, "internalLogEntry", this->debug_nuki_hex_data_);
      InternalLogEntry internalLogEntry{};
      memcpy(&internalLogEntry, data, std::min<size_t>(dataLen, sizeof(internalLogEntry)));
      this->list_of_internal_log_entries_.push_back(internalLogEntry);
      if (this->debug_nuki_readable_data_) {
        log_internal_log_entry(internalLogEntry, true);
      }
      break;
    }
    case Command::MqttConfig :
      if (dataLen < sizeof(this->mqtt_config_)) {
        break;
      }
      memcpy(&this->mqtt_config_, data, sizeof(this->mqtt_config_));
      if (this->network_request_ == Command::RequestMqttConfig) {
        this->network_record_received_ = true;
      }
      if (this->debug_nuki_readable_data_) {
        log_mqtt_config(this->mqtt_config_, true);
      }
      print_buffer((uint8_t*)data, dataLen, false, "mqtt_config", this->debug_nuki_hex_data_);
      break;
    case Command::MqttConfigForMigration : {
      // With the broker password: taken only when it was asked for, and never dumped
      if (this->network_request_ != Command::RequestMqttConfigForMigration ||
          dataLen < sizeof(this->mqtt_config_for_migration_)) {
        break;
      }
      memcpy(&this->mqtt_config_for_migration_, data, sizeof(this->mqtt_config_for_migration_));
      this->network_record_received_ = true;
      if (this->debug_nuki_readable_data_) {
        log_mqtt_config_for_migration(this->mqtt_config_for_migration_, true);
      }
      break;
    }
    case Command::WifiScanEntry : {
      print_buffer((uint8_t*)data, dataLen, false, "wifiScanEntry", this->debug_nuki_hex_data_);
      WifiScanEntry wifiScanEntry{};
      memcpy(&wifiScanEntry, data, std::min<size_t>(dataLen, sizeof(wifiScanEntry)));
      // scan_wifi() starts a new list; capped so it cannot grow without end
      if (this->list_of_wifi_scan_entries_.size() < 40) {
        this->list_of_wifi_scan_entries_.push_back(wifiScanEntry);
      }
      if (this->debug_nuki_readable_data_) {
        log_wifi_scan_entry(wifiScanEntry, true);
      }
      break;
    }
    case Command::WifiConfig : {
      if (dataLen < sizeof(this->wifi_config_)) {
        break;
      }
      memcpy(&this->wifi_config_, data, sizeof(this->wifi_config_));
      if (this->network_request_ == Command::ReadWifiConfig) {
        this->network_record_received_ = true;
      }
      if (this->debug_nuki_readable_data_) {
        log_wifi_config(this->wifi_config_, true);
      }
      print_buffer((uint8_t*)data, dataLen, false, "wifi_config", this->debug_nuki_hex_data_);
      break;
    }
    case Command::WifiConfigForMigration : {
      // With the Wi-Fi password, and never asked for: not kept
      break;
    }
    case Command::GeneralStatistics : {
      if (dataLen < 1) {
        break;
      }
      this->general_statistics_ = GeneralStatistics();
      memcpy(&this->general_statistics_, data, std::min<size_t>(dataLen, sizeof(this->general_statistics_)));
      this->general_statistics_received_ = true;
      if (this->debug_nuki_readable_data_) {
        log_general_statistics(this->general_statistics_, true);
      }
      print_buffer((uint8_t*)data, dataLen, false, "general_statistics", this->debug_nuki_hex_data_);
      break;
    }
    case Command::DailyStatistics : {
      if (dataLen < offsetof(DailyStatistics, version)) {
        // Not even a date
        break;
      }
      this->daily_statistics_ = DailyStatistics();
      memcpy(&this->daily_statistics_, data, std::min<size_t>(dataLen, sizeof(this->daily_statistics_)));
      // retrieve_daily_statistics() starts a new list; capped so it cannot grow without end
      if (this->list_of_daily_statistics_.size() < 31) {
        this->list_of_daily_statistics_.push_back(this->daily_statistics_);
      }
      if (this->debug_nuki_readable_data_) {
        log_daily_statistics(this->daily_statistics_, true);
      }
      print_buffer((uint8_t*)data, dataLen, false, "daily_statistics", this->debug_nuki_hex_data_);
      break;
    }
    case Command::DoorSensorConfig : {
      if (dataLen < offsetof(DoorSensorConfig, doorAjarLoggingEnabled)) {
        // Not even the two settings every lock has
        break;
      }
      this->door_sensor_config_ = DoorSensorConfig();
      memcpy(&this->door_sensor_config_, data, std::min<size_t>(dataLen, sizeof(this->door_sensor_config_)));
      this->door_sensor_config_received_ = true;
      if (this->debug_nuki_readable_data_) {
        log_door_sensor_config(this->door_sensor_config_, true);
      }
      print_buffer((uint8_t*)data, dataLen, false, "door_sensor_config", this->debug_nuki_hex_data_);
      break;
    }
    default:
      NukiBle::handle_return_message(returnCode, data, dataLen);
  }
  this->last_msg_code_received_ = returnCode;
}

void NukiLock::abort_command() {
  NukiBle::abort_command();
  this->config_write_pending_ = false;
  this->advanced_config_write_pending_ = false;
  this->time_control_request_started_ = false;
  this->log_request_started_ = false;
  this->general_statistics_request_started_ = false;
  this->daily_statistics_request_started_ = false;
  this->door_sensor_config_request_started_ = false;
  this->wifi_scan_request_started_ = false;
  this->network_request_ = Command::Empty;
  wipe(&this->mqtt_config_for_migration_, sizeof(this->mqtt_config_for_migration_));
}

void NukiLock::log_error_code(uint8_t error_code) {
  // Always show the human-readable name, not just behind debug_nuki_readable_data - this is
  // reporting an actual error from the lock, not a verbose protocol dump.
  log_lock_error_code(error_code, true);
}

}  // namespace esphome::nuki_hub