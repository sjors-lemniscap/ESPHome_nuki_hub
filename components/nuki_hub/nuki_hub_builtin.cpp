#include "nuki_hub_lock.h"
#include "nuki_ble_utils.h"

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace esphome::nuki_hub {

static const char *const TAG = "nuki_hub.builtin";

// --------------------------------------------------------------------------------------------
// The JSON forms, as Nuki Hub publishes them
// --------------------------------------------------------------------------------------------

namespace json_form {

void builtin_wifi(const WifiConfig &wifi, JsonObject json) {
  json["enabled"] = wifi.wifiEnabled;
  json["serverBridgeId"] = wifi.serverBridgeId;
  json["expertSettings"] = wifi.wifiExpertSettings;
}

void wifi_scan_entry(const WifiScanEntry &entry, JsonObject json) {
  json["ssid"] = util::fixed_string(entry.ssid, sizeof(entry.ssid));
  json["type"] = entry.type;
  json["signal"] = entry.signal;
}

void builtin_mqtt(const MqttConfig &mqtt, JsonObject json) {
  json["enabled"] = mqtt.enabled;
  json["hostName"] = util::fixed_string(mqtt.hostName, sizeof(mqtt.hostName));
  json["userName"] = util::fixed_string(mqtt.userName, sizeof(mqtt.userName));
  json["secureConnection"] = mqtt.secureConnection;
  json["autoDiscovery"] = mqtt.autoDiscovery;
  json["lockingEnabled"] = mqtt.lockingEnabled;
}

}  // namespace json_form

// --------------------------------------------------------------------------------------------
// What a command on builtin/action is made of. It may carry a password.
// --------------------------------------------------------------------------------------------

namespace builtin {

/// Memory for a JSON document that held a password: overwritten before it is given back
class WipingAllocator : public ArduinoJson::Allocator {
 public:
  void *allocate(size_t size) override {
    Header *block = static_cast<Header *>(json_memory()->allocate(sizeof(Header) + size));
    if (block == nullptr) {
      return nullptr;
    }
    block->size = size;
    return block + 1;
  }
  void deallocate(void *memory) override {
    if (memory == nullptr) {
      return;
    }
    Header *block = static_cast<Header *>(memory) - 1;
    wipe(memory, block->size);
    json_memory()->deallocate(block);
  }
  void *reallocate(void *memory, size_t size) override {
    void *moved = this->allocate(size);
    if (moved == nullptr) {
      // As realloc() does: what was there stays
      return nullptr;
    }
    if (memory != nullptr) {
      memcpy(moved, memory, std::min(size, (static_cast<Header *>(memory) - 1)->size));
      this->deallocate(memory);
    }
    return moved;
  }

 private:
  // Before every block: its size, in a place that keeps the block aligned
  union Header {
    size_t size;
    std::max_align_t align;
  };
};

/// A text of at most `size` bytes, into a field filled up with zeros. False for anything else.
bool text_field(JsonVariantConst value, uint8_t *out, size_t size) {
  if (!value.is<const char *>()) {
    return false;
  }
  const char *text = value.as<const char *>();
  const size_t length = strlen(text);
  if (length > size) {
    return false;
  }
  memset(out, 0, size);
  memcpy(out, text, length);
  return true;
}

/// 0 or 1, sent as a number, as text or as true/false. -1 for anything else.
int8_t flag_of(JsonVariantConst value) {
  if (value.is<bool>()) {
    return value.as<bool>() ? 1 : 0;
  }
  const std::string text = util::as_text(value);
  return text == "1" ? 1 : (text == "0" ? 0 : -1);
}

/// The settings to write: what the lock has now (`current`, password included) with the
/// named ones replaced. `named` holds the new texts in its own fields, `flags` -1 for a
/// switch that was not named, in the order enabled, secureConnection, autoDiscovery,
/// lockingEnabled.
void merge_mqtt(const MqttConfigForMigration &current, const int8_t flags[4], bool has_host, bool has_user,
                bool has_passphrase, NewMqttConfig &named) {
  named.enabled = flags[0] >= 0 ? flags[0] : current.enabled;
  named.secureConnection = flags[1] >= 0 ? flags[1] : current.secureConnection;
  named.autoDiscovery = flags[2] >= 0 ? flags[2] : current.autoDiscovery;
  named.lockingEnabled = flags[3] >= 0 ? flags[3] : current.lockingEnabled;
  if (!has_host) {
    memcpy(named.hostName, current.hostName, sizeof(named.hostName));
  }
  if (!has_user) {
    memcpy(named.userName, current.userName, sizeof(named.userName));
  }
  if (!has_passphrase) {
    memcpy(named.passphrase, current.passphrase, sizeof(named.passphrase));
  }
}

}  // namespace builtin

// --------------------------------------------------------------------------------------------
// Smart Lock with Wi-Fi of its own: that Wi-Fi and its MQTT client
// --------------------------------------------------------------------------------------------

Operation NukiHubLock::make_builtin_network_operation() {
  Operation op;
  if (!this->builtin_network_supported_) {
    return op;
  }
  op.name = "query lock built-in network";
  op.retry = false;
  auto stage = std::make_shared<uint8_t>(0);
  op.step = [this, stage] {
    if (*stage == 0) {
      CmdResult result = this->nuki_lock_.request_wifi_config(&this->builtin_wifi_);
      if (result != CmdResult::Success) {
        return result;
      }
      JsonDocument json(json_memory());
      json_form::builtin_wifi(this->builtin_wifi_, json.to<JsonObject>());
      this->publish_json_("/builtin/wifiJson", json);
      this->builtin_network_present_ = true;
      *stage = 1;
      return CmdResult::Working;
    }
    return this->nuki_lock_.request_mqtt_config(&this->builtin_mqtt_);
  };
  op.done = [this, stage](CmdResult result) {
    if (*stage == 0) {
      if (result == CmdResult::Failed) {
        ESP_LOGI(TAG, "The lock has no Wi-Fi of its own, not asking again until the restart");
        this->builtin_network_supported_ = false;
        this->builtin_network_present_ = false;
        this->refresh_discovery_();
      }
      return;
    }
    if (result == CmdResult::Success) {
      // The record has no password, and none is published
      JsonDocument json(json_memory());
      json_form::builtin_mqtt(this->builtin_mqtt_, json.to<JsonObject>());
      this->publish_json_("/builtin/mqttJson", json);
    } else {
      ESP_LOGD(TAG, "Lock built-in MQTT settings: %s", result_to_string(result));
    }
    this->refresh_discovery_();
  };
  return op;
}

namespace {

// A command on builtin/action on its way through the queue. Wiped when the last holder lets go.
struct NetworkChange {
  std::string action;
  std::string request_id;
  uint32_t received_at = 0;
  uint8_t stage = 0;
  const char *verdict = nullptr;
  // scanWifi: seconds
  uint8_t duration = 10;
  // setWifi, setMqtt: enabled, secureConnection, autoDiscovery, lockingEnabled; -1 not named
  int8_t flags[4] = {-1, -1, -1, -1};
  WifiConfig wifi{};
  NewWifiConnection connection{};
  // setMqtt: the texts that were named, and from the first step on all that is written
  bool has_host = false, has_user = false, has_passphrase = false;
  NewMqttConfig mqtt{};
  MqttConfigForMigration current{};

  ~NetworkChange() {
    wipe(&this->connection, sizeof(this->connection));
    wipe(&this->mqtt, sizeof(this->mqtt));
    wipe(&this->current, sizeof(this->current));
  }
};

}  // namespace

// {"action":"scanWifi"}, {"action":"setWifi","enabled":1},
// {"action":"connectWifi","ssid":"...","type":3,"passphrase":"..."} or {"action":"setMqtt", ...}
// with any of enabled, hostName, userName, passphrase, secureConnection, autoDiscovery and
// lockingEnabled. Neither the command nor anything read for it is logged.
void NukiHubLock::handle_builtin_action_(const std::string &payload) {
  // The command may carry a password: it does not stay on the broker
  this->publish_("/builtin/action", "--");

  auto change = std::make_shared<NetworkChange>();
  change->received_at = millis();
  auto answer = [this, change](const char *text) {
    this->answer_on_("/builtin/commandResult", "/builtin/result", change->request_id, change->action, text, false,
                     change->received_at);
  };

  {
    builtin::WipingAllocator memory;
    JsonDocument json(&memory);
    if (deserializeJson(json, payload) || !json.is<JsonObjectConst>()) {
      answer("invalidJson");
      return;
    }
    change->request_id = util::as_text(json["requestId"]);
    change->action = json["action"] | "";
    bool valid = true;
    if (change->action == "scanWifi") {
      if (!json["duration"].isNull()) {
        const std::string text = util::as_text(json["duration"]);
        const unsigned long seconds = util::is_number(text) && text.size() <= 2 ? strtoul(text.c_str(), nullptr, 10) : 0;
        valid = seconds >= 1 && seconds <= 30;
        change->duration = seconds;
      }
    } else if (change->action == "setWifi") {
      change->flags[0] = builtin::flag_of(json["enabled"]);
      valid = change->flags[0] >= 0;
    } else if (change->action == "connectWifi") {
      const std::string type = util::as_text(json["type"]);
      valid = builtin::text_field(json["ssid"], change->connection.ssid, sizeof(change->connection.ssid)) &&
              change->connection.ssid[0] != 0 && util::is_number(type) && type.size() <= 3 &&
              strtoul(type.c_str(), nullptr, 10) <= 255 &&
              // A network without a password is joined with an empty one
              (json["passphrase"].isNull() || builtin::text_field(json["passphrase"], change->connection.passphrase,
                                                                  sizeof(change->connection.passphrase)));
      change->connection.type = valid ? strtoul(type.c_str(), nullptr, 10) : 0;
    } else if (change->action == "setMqtt") {
      static const char *const FLAGS[4] = {"enabled", "secureConnection", "autoDiscovery", "lockingEnabled"};
      for (size_t i = 0; i < 4; i++) {
        if (!json[FLAGS[i]].isNull()) {
          change->flags[i] = builtin::flag_of(json[FLAGS[i]]);
          valid = valid && change->flags[i] >= 0;
        }
      }
      change->has_host = !json["hostName"].isNull();
      change->has_user = !json["userName"].isNull();
      change->has_passphrase = !json["passphrase"].isNull();
      valid = valid &&
              (!change->has_host ||
               builtin::text_field(json["hostName"], change->mqtt.hostName, sizeof(change->mqtt.hostName))) &&
              (!change->has_user ||
               builtin::text_field(json["userName"], change->mqtt.userName, sizeof(change->mqtt.userName))) &&
              (!change->has_passphrase ||
               builtin::text_field(json["passphrase"], change->mqtt.passphrase, sizeof(change->mqtt.passphrase)));
    } else {
      answer("invalidAction");
      return;
    }
    if (!valid) {
      answer("invalidValue");
      return;
    }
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

  const bool scan = change->action == "scanWifi";
  Operation op;
  if (scan) {
    op.name = "scan for wifi networks";
    // One attempt: a second scan is for the client to ask for
    op.retry = false;
    op.step = [this, change] {
      if (change->stage == 0) {
        change->stage = 1;
        this->list_settling_ = false;
        // Should the lock only answer once it has looked around
        this->nuki_lock_.set_command_timeout(this->ble_command_timeout_ + change->duration * 1000);
      }
      CmdResult result = this->list_settling_ ? CmdResult::Success : this->nuki_lock_.scan_wifi(change->duration);
      if (result == CmdResult::Working) {
        return result;
      }
      // One record per network follows, their number is not announced
      return this->settle_list_(result, this->nuki_lock_.get_wifi_scan_entry_list_size());
    };
  } else if (change->action == "setWifi") {
    op.name = "switch lock wifi";
    op.step = [this, change] {
      if (change->stage == 0) {
        // The expert settings are written back as they are
        CmdResult result = this->nuki_lock_.request_wifi_config(&change->wifi);
        if (result == CmdResult::Failed) {
          change->verdict = "noWifiConfig";
        }
        if (result != CmdResult::Success) {
          return result;
        }
        change->stage = 1;
        return CmdResult::Working;
      }
      return this->nuki_lock_.set_wifi_config(change->flags[0] == 1, change->wifi.wifiExpertSettings);
    };
  } else if (change->action == "connectWifi") {
    op.name = "connect lock to wifi";
    // One attempt: with a second the lock would leave the network and join it again
    op.retry = false;
    op.step = [this, change] { return this->nuki_lock_.connect_wifi(change->connection); };
  } else {
    op.name = "change lock mqtt settings";
    op.step = [this, change] {
      if (change->stage == 0) {
        // The lock takes all settings at once and tells the password only in this form:
        // with it, a password that was not named can be written back
        CmdResult result = this->nuki_lock_.request_mqtt_config_for_migration(&change->current);
        if (result == CmdResult::Failed) {
          change->verdict = "noMqttConfig";
        }
        if (result != CmdResult::Success) {
          return result;
        }
        builtin::merge_mqtt(change->current, change->flags, change->has_host, change->has_user,
                            change->has_passphrase, change->mqtt);
        wipe(&change->current, sizeof(change->current));
        change->stage = 1;
        return CmdResult::Working;
      }
      return this->nuki_lock_.set_mqtt_config(change->mqtt);
    };
  }
  op.done = [this, change, scan](CmdResult result) {
    const char *word = change->verdict != nullptr ? change->verdict : result_to_string(result);
    ESP_LOGI(TAG, "Lock built-in network, %s: %s", change->action.c_str(), word);
    if (scan) {
      this->list_settling_ = false;
      this->nuki_lock_.set_command_timeout(this->ble_command_timeout_);
      if (result == CmdResult::Success) {
        std::vector<WifiScanEntry> networks;
        this->nuki_lock_.get_wifi_scan_entries(&networks);
        JsonDocument doc(json_memory());
        JsonArray list = doc.to<JsonArray>();
        for (const auto &network : networks) {
          json_form::wifi_scan_entry(network, list.add<JsonObject>());
        }
        this->publish_json_("/builtin/wifiScanJson", doc);
      }
    } else if (result == CmdResult::Success) {
      // The lock answers these, whatever it said before
      this->builtin_network_supported_ = true;
      this->want_builtin_network_ = true;
    }
    wipe(&change->connection, sizeof(change->connection));
    wipe(&change->mqtt, sizeof(change->mqtt));
    wipe(&change->current, sizeof(change->current));
    this->answer_on_("/builtin/commandResult", "/builtin/result", change->request_id, change->action, word,
                     change->verdict == nullptr && result == CmdResult::Failed, change->received_at);
  };
  this->enqueue(std::move(op));
}

}  // namespace esphome::nuki_hub
