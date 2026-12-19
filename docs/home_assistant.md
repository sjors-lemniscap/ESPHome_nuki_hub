# Home Assistant and automations

The ways a `nuki_hub` device shows up in Home Assistant, and the automations on the ESP32 itself. Setup is in [nuki_hub.md](nuki_hub.md).

## Home Assistant

Three ways, which can be combined:

- **MQTT discovery** (`homeassistant_discovery: true`): a lock, battery and ring binary
  sensors, for a Smart Lock also battery level, charging and
  the door sensor battery (disabled until enabled in Home Assistant), signal, state, last user and
  keypad entry count, announced below `homeassistant/`. With a keypad also its battery
  voltage, temperature and firmware version (from `keypad/infoJson`, a Keypad 2 only); they
  are taken back when the device has no keypad. From the activity log: the last firmware
  update (version and time), and for a Smart Lock with a keypad the last keypad error and
  the last keypad theft detection. For a Smart Lock its counters (lock and unlatch actions,
  unexpected reboots, last reboot, and of the latest day the lock actions and the average
  temperature), with a keypad the number of fingerprints. All of these are listed under
  [Entities of MQTT discovery](#entities-of-mqtt-discovery).
- **ESPHome API**: `lock`, `binary_sensor`, `sensor` and `text_sensor` platforms. Besides
  the entities they name, each takes `topics:`, a list of entities that follow anything the
  device publishes (see below).
- **Automations** on the ESP32 itself, see above.

```yaml
api:

lock:
  - platform: nuki_hub
    nuki_hub_id: entrance
    name: Entrance

binary_sensor:
  - platform: nuki_hub
    nuki_hub_id: entrance
    available:
      name: Entrance available
    battery_critical:
      name: Entrance battery critical
    keypad_battery_critical:
      name: Entrance keypad battery critical
    ring:
      name: Entrance bell

sensor:
  - platform: nuki_hub
    nuki_hub_id: entrance
    rssi:
      name: Entrance signal
    keypad_entries:
      name: Entrance keypad entries
    keypad_fingerprints:
      name: Entrance keypad fingerprints

text_sensor:
  - platform: nuki_hub
    nuki_hub_id: entrance
    state:
      name: Entrance state
    last_user:
      name: Entrance last user
```

**Keypad codes from Home Assistant without MQTT.** `nuki_hub.command` and `on_message`
carry the same JSON over the ESPHome API: the command goes in through an API action, the
answer comes back as a Home Assistant event.

```yaml
api:
  homeassistant_services: true
  actions:
    - action: keypad_command
      variables:
        payload: string
      then:
        - nuki_hub.command:
            id: entrance
            topic: /keypad/actionJson
            payload: !lambda "return payload;"

nuki_hub:
  - id: entrance
    # ...
    on_message:
      - if:
          condition:
            lambda: 'return topic == "/keypad/result" || topic == "/keypad/json";'
          then:
            - homeassistant.event:
                event: esphome.nuki_hub
                data:
                  topic: !lambda "return topic;"
                  payload: !lambda "return payload;"
```

In Home Assistant, `esphome.<node>_keypad_command` with
`payload: '{"action":"add","name":"guest","code":345678,"requestId":"1"}'` adds the code, and
the event `esphome.nuki_hub` brings `{"requestId":"1","result":"success","codeId":105,...}`.
(ESPHome's API actions can only return data directly when they are written in YAML with
`api.respond`, which cannot wait for a Bluetooth command; hence the event.)

If Home Assistant is not always connected, set `api: reboot_timeout: 0s`: ESPHome otherwise
restarts the ESP32 after 15 minutes without an API client.

### Entities from topics

Anything in the [topics](topics.md#topics) table can be an entity of the ESPHome API, without a
broker:

```yaml
text_sensor:
  - platform: nuki_hub
    nuki_hub_id: entrance
    topics:
      - topic: /trigger
        name: Trigger
      - topic: /doorSensorState      # Smart Lock
        name: Door
sensor:
  - platform: nuki_hub
    nuki_hub_id: entrance
    topics:
      - topic: /keypad/count
        name: Keypad codes
binary_sensor:
  - platform: nuki_hub
    nuki_hub_id: entrance
    topics:
      - topic: /continuousMode
        name: Continuous mode
        payload_on: "on"
```

A sensor takes payloads that are a number, a binary sensor is on while the payload equals
`payload_on` (default `1`).

With `key:` an entity follows one value of a JSON topic:

```yaml
sensor:
  - platform: nuki_hub
    nuki_hub_id: front_door
    topics:
      - topic: /battery/basicJson    # Smart Lock
        key: level
        name: Battery
        unit_of_measurement: "%"
binary_sensor:
  - platform: nuki_hub
    nuki_hub_id: front_door
    topics:
      - topic: /battery/basicJson
        key: charging
        name: Battery charging
        device_class: battery_charging
```

### Settings

With MQTT discovery the main settings are announced as switches, numbers and selects of
the device (LED, button, sounds, timeouts, button and fob actions; for a Smart Lock auto
lock, night mode, durations, fob and button actions, battery type and motor speed). They read `configuration/basicJson` and
`configuration/advancedJson` and write through `configuration/action`.

The settings of a Keypad 2 are announced too, when the device has a keypad: they read
`keypad/configJson` and write through `keypad/configAction`, which needs `keypad_control`.
So are those of a Smart Lock's door sensor (`doorSensor/configJson`,
`doorSensor/configAction`). A lock has a door sensor when its `doorSensorState` is anything
but `unavailable`: a sensor that was switched off stays, so it can be switched on again.
A Smart Lock with Wi-Fi of its own gets a switch for that Wi-Fi and one for its MQTT client
(`builtin/wifiJson`, `builtin/mqttJson`, written through `builtin/action`), once it has
answered the request for them. Mind that the first switches off what the lock's own apps
and Nuki's cloud reach it by. Joining a network and the broker settings need
`builtin/action` itself, see [topics](topics.md#topics).
The activity log switch reads `logEnabled` and writes `logEnabledAction`, for a Smart Lock
and an Opener alike. (A Smart Lock had it as "Activity log" before, read from the
configuration topic, which only has the state once the lock was asked for it; that entity
is taken back.)

Without a broker the same settings are entities of the ESPHome API. Add the ones you want
with a name; a key the device type does not have is reported in the log and stays unavailable.

```yaml
switch:
  - platform: nuki_hub
    nuki_hub_id: front_door
    pairing_mode:
      name: Pairing mode
    auto_lock_enabled:
      name: Auto lock
    night_mode_enabled:
      name: Night mode

number:
  - platform: nuki_hub
    nuki_hub_id: front_door
    auto_lock_timeout:
      name: Auto lock timeout
    led_brightness:
      name: LED brightness

select:
  - platform: nuki_hub
    nuki_hub_id: front_door
    single_button_press_action:
      name: Button, single press
    motor_speed:
      name: Motor speed

button:
  - platform: nuki_hub
    nuki_hub_id: front_door
    unpair:
      name: Unpair
    request_calibration:
      name: Calibrate
```

| Platform | Smart Lock | Opener | Both |
| --- | --- | --- | --- |
| `switch` | `bluetooth_pairing_enabled`, `auto_unlatch`, `led_enabled`, `night_mode_enabled`, `night_mode_auto_lock_enabled`, `night_mode_auto_unlock_disabled`, `night_mode_immediate_lock_on_start_enabled`, `auto_lock_enabled`, `auto_unlock_disabled`, `immediate_auto_lock_enabled`, `auto_update_enabled`, `single_lock_enabled`, `dst_mode_enabled`, `auto_battery_type_detection_enabled`, `slow_speed_during_night_mode_enabled`, `detached_cylinder_enabled`, `keypad_theft_detection`, `door_sensor_enabled`, `door_ajar_logging`, `door_status_mismatch_logging`, `builtin_wifi`, `builtin_mqtt` | `led_flash_enabled`, `sound_confirmation`, `disable_rto_after_ring`, `random_electric_strike_delay` | `pairing_mode`, `button_enabled`, `logging_enabled` |
| `number` | `led_brightness`, `timezone_offset`, `lock_n_go_timeout`, `auto_lock_timeout`, `unlatch_duration`, `unlocked_position_offset`, `locked_position_offset`, `single_locked_position_offset`, `unlocked_to_locked_transition_offset`, `door_ajar_timeout` | `sound_level`, `rto_timeout`, `electric_strike_delay`, `electric_strike_duration`, `doorbell_suppression_duration` | `keypad_led_brightness`, `keypad_battery_type`, `keypad_button_mode`, `keypad_lock_action` (Keypad 2) |
| `select` | `timezone`, `advertising_mode`, `battery_type`, `motor_speed` | `sound_ring`, `sound_open`, `sound_rto`, `sound_cm`, `doorbell_suppression` | `single_button_press_action`, `double_button_press_action`, `fob_action_1` to `3` |
| `button` | `request_calibration`, `builtin_wifi_scan` | | `unpair`, `reboot` (the Nuki device), `query_state`, `query_config`, `query_battery`, `query_keypad` |

Changing a setting needs the security PIN. The configuration is read again after every
write, so an entity shows what the device really has.

Every authorization and every time control entry is a switch that enables and disables it,
like the keypad entries with `keypad_topic_per_entry`. Switches of entries that are gone
are withdrawn, also those left from before a restart. Mind that the keypad and the apps are
authorizations themselves: switching one off locks it out.

### Entities of MQTT discovery

Besides the lock, the battery, ring, signal, state, last user and keypad entry entities and
the settings above. "Needs" says when an entity is announced; without it the entity is taken
back.

| Entity | Kind | Reads | Needs |
| --- | --- | --- | --- |
| Activity log enabled | switch | `logEnabled`, writes `logEnabledAction` | |
| Keypad battery voltage, Keypad temperature, Keypad firmware version | sensor | `keypad/infoJson` | a keypad (values come from a Keypad 2 only) |
| Last firmware update | sensor | `info/lastFirmwareUpdateJson`: version and time | |
| Keypad last theft detection | sensor | `keypad/lastTheftDetection` | a Smart Lock with a keypad |
| Keypad last error | sensor | `keypad/lastErrorJson`: time and error source | a Smart Lock with a keypad |
| Keypad LED brightness (0 to 5) | number | `keypad/configJson`, writes `keypad/configAction` | a keypad (a Keypad 2 has these settings) |
| Keypad battery type (0 to 2), Keypad button mode (0 or 1), Keypad lock action (0 to 4) | number, disabled until enabled in Home Assistant | the same | a keypad |
| Keypad theft detection | switch | the same; stays unknown on a device whose `keypad/configJson` has no `theftDetection` | a keypad |
| Keypad settings update pending | binary sensor, disabled until enabled | `keypad/configJson` | a keypad |
| Keypad fingerprints | sensor | `keypad/fingerprintsJson`: how many are stored | a keypad (a Keypad 2 has them) |
| Lock actions, Unlatch actions, Unexpected reboots | sensor, counting up | `statistics/generalJson` | a Smart Lock |
| Last reboot | sensor | `statistics/generalJson` | a Smart Lock |
| Lock actions (latest day), Average temperature (latest day) | sensor, disabled until enabled | `statistics/dailyJson`: the day with the latest date | a Smart Lock |
| Door sensor enabled | switch | `doorSensor/configJson`, writes `doorSensor/configAction` | a Smart Lock with a door sensor |
| Door ajar timeout (0 to 255) | number | the same | a Smart Lock with a door sensor |
| Door ajar logging, Door status mismatch logging | switch, disabled until enabled | the same; unknown on a lock that does not report them | a Smart Lock with a door sensor |
| Built-in Wi-Fi | switch, disabled until enabled | `builtin/wifiJson`, writes `builtin/action` | a Smart Lock that answered for its own Wi-Fi |
| Built-in MQTT | switch, disabled until enabled | `builtin/mqttJson`, writes `builtin/action` | the same |
| Built-in MQTT broker | sensor, disabled until enabled | `builtin/mqttJson`: the host name | the same |
| Built-in Wi-Fi scan | button, disabled until enabled | writes `builtin/action`; the networks come on `builtin/wifiScanJson` | the same |

The three from the activity log stay unknown until the log holds such an entry that was not
published before. The statistics sensors stay unknown on a lock that refuses the requests
for them.

Over the ESPHome API the same values are entities from topics, see above:

```yaml
text_sensor:
  - platform: nuki_hub
    nuki_hub_id: front_door
    topics:
      - topic: /info/lastFirmwareUpdateJson
        key: firmwareVersion
        name: Last firmware update
      - topic: /keypad/lastTheftDetection
        name: Keypad last theft detection
      - topic: /keypad/lastErrorJson
        key: time
        name: Keypad last error
      - topic: /statistics/generalJson
        key: lastReboot
        name: Last reboot
sensor:
  - platform: nuki_hub
    nuki_hub_id: front_door
    keypad_fingerprints:
      name: Keypad fingerprints
    topics:
      - topic: /statistics/generalJson
        key: lockActionCount
        name: Lock actions
        state_class: total_increasing
      - topic: /statistics/generalJson
        key: unlatchCount
        name: Unlatch actions
        state_class: total_increasing
      - topic: /statistics/generalJson
        key: unexpectedReboots
        name: Unexpected reboots
binary_sensor:
  - platform: nuki_hub
    nuki_hub_id: front_door
    topics:
      - topic: /keypad/configJson
        key: updatePending
        name: Keypad settings update pending
```

`topics:` reads a key of a JSON object. The two sensors of the latest day read a list
(`statistics/dailyJson`) and exist with MQTT discovery only.

### After a start

The entities are announced a few at a time, with a look at the free memory in between: a
device with its settings is about forty messages for an Opener and about seventy for a Smart
Lock, complete after a few seconds.

### Availability

Entities announced over MQTT are available when the Nuki device answers (`availability`) and
the ESP32 is connected to the broker. The second is the last will of the `mqtt:` component:
give `birth_message` and `will_message` the same topic, as in the example, or leave both at
ESPHome's default.

### Coming from Nuki Hub

Nuki Hub's own discovery topics stay on the broker when the ESP32 is flashed, and with them
its entities in Home Assistant, next to the new ones. Publish `1` to
`<prefix>/maintenance/removeNukiHubDiscovery` once to clear those of the Nuki device. The
topics of the Nuki Hub device itself (restart, Wi-Fi signal, firmware) are below
`homeassistant/+/<hub id>/` and have to be cleared by hand or with the device removed in
Home Assistant.

## ESPHome automations

```yaml
button:
  - platform: template
    name: Open entrance
    on_press:
      - if:
          condition:
            nuki_hub.available: entrance
          then:
            - nuki_hub.action:
                id: entrance
                action: electricStrikeActuation
```

| | |
| --- | --- |
| `nuki_hub.action` | Queues a lock action by its name, see `action` under [Topics](topics.md#topics). `action` can be a lambda |
| `nuki_hub.command` | Does what a message on a command topic does: `topic` is the part after `<prefix>/<kind>` (`/keypad/actionJson`, `/keypad/syncJson`, `/timecontrol/action`, ...), `payload` the message. Works without MQTT |
| `on_message` (trigger, in the `nuki_hub:` entry) | Fires for everything published below `<prefix>/<kind>` (not the `maintenance` and `info` topics of the ESP32), with `topic` (same form) and `payload`. Works without MQTT |
| `nuki_hub.set_pairing_mode` | `pairing_mode: true` looks for a Nuki device in pairing mode until one is paired |
| `nuki_hub.unpair` | Forgets the pairing |
| `nuki_hub.set_action_options` | `force`, `auto_unlock` and `name_suffix` for the next lock action only, also one from the lock entity. See [topics](topics.md) |
| `nuki_hub.set_security_pin` | Replaces the `security_pin` of the configuration (templatable). Kept in flash and stronger than the YAML, also after a new firmware; `0` goes back to the YAML |
| `on_paired` (trigger, in the `nuki_hub:` entry) | A pairing was made |
| `on_pairing_mode_on`, `on_pairing_mode_off` (triggers) | Pairing mode was switched |
| `nuki_hub.paired` | Condition: a pairing is stored |
| `nuki_hub.available` | Condition: the Nuki device answered the last commands and is advertising |
