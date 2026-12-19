#include "nuki_hub_settings.h"

#include "esphome/core/log.h"

#include <cmath>

namespace esphome::nuki_hub {

static const char *const TAG = "nuki_hub.setting";

bool NukiHubSettingBase::attach_(NukiHubComponent::DiscoverySetting &setting,
                                 std::function<void(JsonVariantConst)> &&on_value) {
  if (!this->parent_->setting_info(this->key_, setting)) {
    ESP_LOGE(TAG, "A Nuki %s has no setting '%s'", this->parent_->kind(), this->key_);
    return false;
  }
  // Both point into the program's constants
  const char *key = this->json_key_ = setting.key;
  if (setting.command_topic != nullptr) {
    this->command_topic_ = setting.command_topic;
  }
  if (setting.command_prefix != nullptr) {
    this->command_prefix_ = setting.command_prefix;
  }
  const char *state_topic = setting.state_topic != nullptr
                                ? setting.state_topic
                                : (setting.advanced ? "/configuration/advancedJson" : "/configuration/basicJson");
  if (key[0] == 0) {
    // The topic is the value
    this->parent_->add_topic_listener(state_topic, [on_value = std::move(on_value)](const char *payload) {
      JsonDocument value(json_memory());
      if (!deserializeJson(value, payload) && !value.isNull()) {
        on_value(value.as<JsonVariantConst>());
      }
    });
    return true;
  }
  this->parent_->add_json_listener(state_topic, [key, on_value = std::move(on_value)](JsonObjectConst json) {
    JsonVariantConst value = json[key];
    if (!value.isNull()) {
      on_value(value);
    }
  });
  return true;
}

// An entity does not show what was sent: the configuration is read again after every write
// and the entity shows what the device reports then.
void NukiHubSettingBase::write_(const std::string &value) {
  if (this->json_key_[0] == 0) {
    this->parent_->command(this->command_topic_, value);
    return;
  }
  std::string payload = "{";
  payload += this->command_prefix_;
  payload += "\"";
  payload += this->json_key_;
  payload += "\":\"";
  payload += value;
  payload += "\"}";
  this->parent_->command(this->command_topic_, payload);
}

#ifdef USE_SWITCH
void NukiHubSettingSwitch::setup() {
  NukiHubComponent::DiscoverySetting setting;
  if (!this->attach_(setting, [this](JsonVariantConst value) { this->publish_state(value.as<int>() != 0); })) {
    this->mark_failed();
  }
}

void NukiHubSettingSwitch::write_state(bool state) {
  this->write_(state ? "1" : "0");
}

void NukiHubPairingModeSwitch::setup() {
  this->publish_state(this->parent_->pairing_mode());
  this->parent_->add_on_state_callback([this] {
    if (this->state != this->parent_->pairing_mode()) {
      this->publish_state(this->parent_->pairing_mode());
    }
  });
}
#endif

#ifdef USE_NUMBER
void NukiHubSettingNumber::setup() {
  NukiHubComponent::DiscoverySetting setting;
  if (!this->attach_(setting, [this](JsonVariantConst value) { this->publish_state(value.as<float>()); })) {
    this->mark_failed();
    return;
  }
  this->traits.set_min_value(setting.min);
  this->traits.set_max_value(setting.max);
  this->traits.set_step(1);
}

void NukiHubSettingNumber::control(float value) {
  this->write_(to_string((long) lroundf(value)));
}
#endif

#ifdef USE_SELECT
void NukiHubSettingSelect::setup() {
  NukiHubComponent::DiscoverySetting setting;
  if (!this->attach_(setting, [this](JsonVariantConst value) {
        const char *text = value.as<const char *>();
        if (text != nullptr && this->has_option(text)) {
          this->publish_state(text);
        }
      })) {
    this->mark_failed();
    return;
  }
  // The names are constants of the program, the table that points at them has to stay as well
  const size_t count = setting.options.size();
  const char **table = new const char *[count];
  for (size_t i = 0; i < count; i++) {
    table[i] = setting.options[i];
  }
  this->traits.set_options_static(table, count);
}

void NukiHubSettingSelect::control(size_t index) {
  this->write_(this->option_at(index));
}
#endif

#ifdef USE_BUTTON
void NukiHubButton::press_action() {
  if (this->topic_ == nullptr) {
    this->parent_->unpair();
  } else {
    this->parent_->command(this->topic_, this->payload_);
  }
}
#endif

}  // namespace esphome::nuki_hub
