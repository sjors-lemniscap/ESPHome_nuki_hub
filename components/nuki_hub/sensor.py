"""Sensors of a nuki_hub device for the ESPHome API."""
import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import sensor
from esphome.const import (
    DEVICE_CLASS_SIGNAL_STRENGTH,
    ENTITY_CATEGORY_DIAGNOSTIC,
    STATE_CLASS_MEASUREMENT,
    UNIT_DECIBEL_MILLIWATT,
)

from . import CONF_NUKI_HUB_ID, NukiHubComponent

DEPENDENCIES = ["nuki_hub"]

CONF_RSSI = "rssi"
CONF_KEYPAD_ENTRIES = "keypad_entries"
CONF_KEYPAD_FINGERPRINTS = "keypad_fingerprints"
CONF_TOPICS = "topics"
CONF_TOPIC = "topic"
CONF_KEY = "key"


def _topic(value):
    value = cv.string_strict(value)
    if not value.startswith("/") or "#" in value or "+" in value:
        raise cv.Invalid("A topic below the device, as in the documentation, starting with '/': /trigger")
    return value


CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(CONF_NUKI_HUB_ID): cv.use_id(NukiHubComponent),
        cv.Optional(CONF_RSSI): sensor.sensor_schema(
            unit_of_measurement=UNIT_DECIBEL_MILLIWATT,
            device_class=DEVICE_CLASS_SIGNAL_STRENGTH,
            state_class=STATE_CLASS_MEASUREMENT,
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
            accuracy_decimals=0,
        ),
        cv.Optional(CONF_KEYPAD_ENTRIES): sensor.sensor_schema(
            icon="mdi:dialpad", entity_category=ENTITY_CATEGORY_DIAGNOSTIC, accuracy_decimals=0
        ),
        # The fingerprints stored on a Keypad 2
        cv.Optional(CONF_KEYPAD_FINGERPRINTS): sensor.sensor_schema(
            icon="mdi:fingerprint",
            state_class=STATE_CLASS_MEASUREMENT,
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
            accuracy_decimals=0,
        ),
        # Any topic with a number as its payload: /rssi, /keypad/count, ...
        # With key: one number of a JSON topic, /battery/basicJson and level
        cv.Optional(CONF_TOPICS): cv.ensure_list(
            sensor.sensor_schema().extend(
                {cv.Required(CONF_TOPIC): _topic, cv.Optional(CONF_KEY): cv.string_strict}
            )
        ),
    }
)


async def to_code(config):
    parent = await cg.get_variable(config[CONF_NUKI_HUB_ID])
    for key in (CONF_RSSI, CONF_KEYPAD_ENTRIES, CONF_KEYPAD_FINGERPRINTS):
        if conf := config.get(key):
            var = await sensor.new_sensor(conf)
            cg.add(getattr(parent, f"set_{key}_sensor")(var))
    for conf in config.get(CONF_TOPICS, []):
        var = await sensor.new_sensor(conf)
        if CONF_KEY in conf:
            cg.add(parent.add_json_sensor(conf[CONF_TOPIC], conf[CONF_KEY], var))
        else:
            cg.add(parent.add_topic_sensor(conf[CONF_TOPIC], var))
