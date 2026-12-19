"""Host test for what is published about a Keypad 2, of the lock's statistics and of the rarer
activity log entries: the records as the device sends them (sizes and offsets of the packed
structs) and their JSON forms. And for the entities announced to Home Assistant from them.

Needs a C++ compiler and the ArduinoJson headers, see test_nuki_hub_util.py.
"""
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_nuki_hub_util import PRELUDE, find_arduinojson

ROOT = Path(__file__).resolve().parents[1]
COMPONENT = ROOT / "components/nuki_hub"

# name -> header it is defined in
STRUCTS = {
    "AccessoryInfo": "nuki_accessories.h",
    "Keypad2Config": "nuki_accessories.h",
    "NewKeypad2Config": "nuki_accessories.h",
    "NewKeypad2ConfigExtended": "nuki_accessories.h",
    "FingerprintEntry": "nuki_accessories.h",
    "GeneralStatistics": "nuki_ble_constants.h",
    "DailyStatistics": "nuki_ble_constants.h",
    "DoorSensorConfig": "nuki_ble_constants.h",
}

TESTS = r'''
}  // namespace esphome::nuki_hub

using namespace esphome::nuki_hub;

template<typename T> static std::string form(void (*to_json)(const T &, JsonObject), const T &value) {
  JsonDocument doc;
  to_json(value, doc.to<JsonObject>());
  std::string text;
  serializeJson(doc, text);
  return text;
}

// A record as it arrives: what the device left out stays at the default
template<typename T> static T received(const uint8_t *data, size_t length) {
  T value{};
  memcpy(static_cast<void *>(&value), data, std::min(length, sizeof(T)));
  return value;
}

int main() {
  {
    // date, id, type, firmware, hardware, variant, voltage, temperature, event type + 38 bytes
    static_assert(offsetof(AccessoryInfo, accessoryNukiId) == 7);
    static_assert(offsetof(AccessoryInfo, hardwareRevision) == 15);
    static_assert(offsetof(AccessoryInfo, mostRecentBatteryVoltage) == 18);
    static_assert(offsetof(AccessoryInfo, mostRecentEventType) == 21);
    static_assert(sizeof(AccessoryInfo) == 60);
    const uint8_t data[] = {0xEA, 0x07, 12, 19, 13, 30, 53, 0x78, 0x56, 0x34, 0x12, 5, 1, 9, 2, 3, 1, 7,
                            0x7C, 0x15, 0xFB, 1, 1, 2, 3, 4};
    const AccessoryInfo info = received<AccessoryInfo>(data, sizeof(data));
    assert(form(json_form::accessory_info, info) ==
           R"({"nukiId":305419896,"type":5,"firmwareVersion":"1.9.2","hardwareRevision":"3.1",)"
           R"("batteryVoltage":5.5,"temperature":-5,"lastUpdate":"2026-12-19 13:30:53"})");
    // Older firmware ends after the hardware revision
    const AccessoryInfo early = received<AccessoryInfo>(data, 17);
    assert(early.mostRecentBatteryVoltage == 0 && early.mostRecentEventType == 0);
  }
  {
    static_assert(sizeof(Keypad2Config) == 8);
    // What SetKeypad2Config takes: exactly these four bytes, in this order
    static_assert(sizeof(NewKeypad2Config) == 4);
    static_assert(offsetof(NewKeypad2Config, ledBrightness) == 0 && offsetof(NewKeypad2Config, batteryType) == 1);
    static_assert(offsetof(NewKeypad2Config, buttonMode) == 2 && offsetof(NewKeypad2Config, lockAction) == 3);
    // And from a lock that reports the newer settings: those four, nfcMode, nfcPollingInterval, theftDetection
    static_assert(sizeof(NewKeypad2ConfigExtended) == 7);
    static_assert(offsetof(NewKeypad2ConfigExtended, basic) == 0 && offsetof(NewKeypad2ConfigExtended, nfcMode) == 4);
    static_assert(offsetof(NewKeypad2ConfigExtended, nfcPollingInterval) == 5);
    static_assert(offsetof(NewKeypad2ConfigExtended, theftDetection) == 6);
    const uint8_t data[] = {1, 3, 2, 1, 4, 1, 20, 0};
    assert(form(json_form::keypad2_config, received<Keypad2Config>(data, 5)) ==
           R"({"updatePending":1,"ledBrightness":3,"batteryType":2,"buttonMode":1,"lockAction":4})");
    assert(form(json_form::keypad2_config, received<Keypad2Config>(data, 7)) ==
           R"({"updatePending":1,"ledBrightness":3,"batteryType":2,"buttonMode":1,"lockAction":4,)"
           R"("nfcMode":1,"nfcPollingInterval":20})");
    assert(form(json_form::keypad2_config, received<Keypad2Config>(data, 8)) ==
           R"({"updatePending":1,"ledBrightness":3,"batteryType":2,"buttonMode":1,"lockAction":4,)"
           R"("nfcMode":1,"nfcPollingInterval":20,"theftDetection":0})");
  }
  {
    // id[32], keypadCodeId u16, name[20]
    static_assert(sizeof(FingerprintEntry) == 54);
    static_assert(offsetof(FingerprintEntry, keypadCodeId) == 32 && offsetof(FingerprintEntry, name) == 34);
    uint8_t data[54] = {0};
    for (int i = 0; i < 32; i++) {
      data[i] = 0xA0 + i;
    }
    data[32] = 0x39;
    data[33] = 0x30;
    memset(&data[34], 'n', 20);  // a name that fills the field has no terminator
    const std::string hex = "a0a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebf";
    assert(form(json_form::fingerprint_entry, received<FingerprintEntry>(data, sizeof(data))) ==
           R"({"fingerprintId":")" + hex + R"(","keypadCodeId":12345,"name":"nnnnnnnnnnnnnnnnnnnn"})");

    uint8_t id[32];
    assert(json_form::fingerprint_id_from_hex(hex.c_str(), id) && memcmp(id, data, 32) == 0);
    std::string upper = hex;
    std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) { return toupper(c); });
    assert(json_form::fingerprint_id_from_hex(upper.c_str(), id) && memcmp(id, data, 32) == 0);
    assert(!json_form::fingerprint_id_from_hex(nullptr, id));
    assert(!json_form::fingerprint_id_from_hex("", id));
    assert(!json_form::fingerprint_id_from_hex(hex.substr(0, 62).c_str(), id));
    assert(!json_form::fingerprint_id_from_hex((hex + "00").c_str(), id));
    assert(!json_form::fingerprint_id_from_hex((hex.substr(0, 62) + "g0").c_str(), id));
    // strtoul would take these
    assert(!json_form::fingerprint_id_from_hex((hex.substr(0, 62) + " 1").c_str(), id));
    assert(!json_form::fingerprint_id_from_hex((hex.substr(0, 62) + "-1").c_str(), id));
    assert(!json_form::fingerprint_id_from_hex((hex.substr(0, 62) + "0x").c_str(), id));
  }
  {
    static_assert(sizeof(GeneralStatistics) == 31);
    static_assert(offsetof(GeneralStatistics, lastRebootDateYear) == 11);
    static_assert(offsetof(GeneralStatistics, initialBatteryVoltage) == 25);
    const uint8_t data[] = {1, 0xE8, 0x07, 3, 14, 4, 0, 0x10, 0x27, 0xE8, 0x03, 0xEA, 0x07, 12, 1, 6, 7, 8,
                            0xEA, 0x07, 11, 30, 22, 5, 0, 0x70, 0x17, 200, 0, 2, 0};
    static_assert(sizeof(data) == sizeof(GeneralStatistics));
    assert(form(json_form::general_statistics, received<GeneralStatistics>(data, sizeof(data))) ==
           R"({"version":1,"firstCalibration":"2024-03-14","calibrationCount":4,"lockActionCount":10000,)"
           R"("unlatchCount":1000,"lastReboot":"2026-12-01 06:07:08","lastCharge":"2026-11-30 22:05:00",)"
           R"("initialBatteryVoltage":6,"actionsDuringBatteryCycle":200,"unexpectedReboots":2})");
    // Whatever the device sends, the date fits
    GeneralStatistics odd{};
    odd.firstCalibrationYear = 65535;
    odd.firstCalibrationMonth = 255;
    odd.firstCalibrationDay = 255;
    JsonDocument doc;
    json_form::general_statistics(odd, doc.to<JsonObject>());
    assert(strlen(doc["firstCalibration"].as<const char *>()) == 10);
  }
  {
    static_assert(sizeof(DailyStatistics) == 48);
    static_assert(offsetof(DailyStatistics, version) == 4);
    static_assert(offsetof(DailyStatistics, maxTemperature) == 29);
    static_assert(offsetof(DailyStatistics, idleTime) == 36);
    const uint8_t data[] = {0xEA, 0x07, 12, 18, 1, 7, 0, 1, 0, 0x2C, 0x01, 0x84, 0x03, 0x7C, 0x15, 3, 0, 0, 0,
                            0x90, 0x01, 0xE8, 0x03, 0x18, 0x15, 40, 0, 41, 0, 25, 0xFD, 11, 6, 0, 90, 80,
                            0x80, 0x51, 0x01, 0x00, 0x10, 0x0E, 0, 0, 60, 0, 0, 0};
    static_assert(sizeof(data) == sizeof(DailyStatistics));
    assert(form(json_form::daily_statistics, received<DailyStatistics>(data, sizeof(data))) ==
           R"({"date":"2026-12-18","successfulLockActions":7,"erroneousLockActions":1,"avgCurrentLock":300,)"
           R"("maxCurrentLock":900,"batteryMinStartVoltageLock":5.5,"successfulUnlatchActions":3,)"
           R"("erroneousUnlatchActions":0,"avgCurrentUnlatch":400,"maxCurrentUnlatch":1000,)"
           R"("batteryMinStartVoltageUnlatch":5.4,"incomingCommands":40,"outgoingCommands":41,)"
           R"("maxTemperature":25,"minTemperature":-3,"avgTemperature":11,"doorSensorStatusChanges":6,)"
           R"("maxBatteryPercentage":90,"minBatteryPercentage":80,"idleTime":86400,"connectionTime":3600,)"
           R"("actionTime":60})");
  }
  {
    // enabled, doorAjarTimeout, and from newer firmware the two logging switches: read and written alike
    static_assert(sizeof(DoorSensorConfig) == 4);
    static_assert(offsetof(DoorSensorConfig, enabled) == 0 && offsetof(DoorSensorConfig, doorAjarTimeout) == 1);
    static_assert(offsetof(DoorSensorConfig, doorAjarLoggingEnabled) == 2);
    static_assert(offsetof(DoorSensorConfig, doorStatusMismatchLoggingEnabled) == 3);
    const uint8_t data[] = {1, 30, 1, 0};
    assert(form(json_form::door_sensor_config, received<DoorSensorConfig>(data, 4)) ==
           R"({"enabled":1,"doorAjarTimeout":30,"doorAjarLoggingEnabled":1,"doorStatusMismatchLoggingEnabled":0})");
    // What the lock left out is not made up
    assert(form(json_form::door_sensor_config, received<DoorSensorConfig>(data, 3)) ==
           R"({"enabled":1,"doorAjarTimeout":30,"doorAjarLoggingEnabled":1})");
    assert(form(json_form::door_sensor_config, received<DoorSensorConfig>(data, 2)) ==
           R"({"enabled":1,"doorAjarTimeout":30})");
  }
  {
    // Activity log entries beyond the documented seven, by their type byte
    auto data_form = [](uint8_t type, const uint8_t *data) {
      JsonDocument doc;
      json_form::lock_log_data(type, data, doc.to<JsonObject>());
      std::string text;
      serializeJson(doc, text);
      return text;
    };
    const uint8_t data[5] = {4, 12, 3, 0, 0};
    assert(data_form(0x08, data) == R"({"warningType":4,"ajarTimeout":12})");
    assert(data_form(0x09, data) == R"({"errorSource":4,"completionStatus":12})");
    assert(data_form(0x0A, data) == R"({"firmwareVersion":"4.12.3"})");
    assert(data_form(0x0C, data) == R"({"error":4})");
    assert(data_form(0x0E, data) == R"({"completionStatus":4})");
    // The documented types and the one without data add nothing here
    for (uint8_t type : {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x0B, 0x0D, 0x0F, 0xFF}) {
      assert(data_form(type, data) == "{}");
    }
    // Whatever the bytes are, the version fits
    const uint8_t high[3] = {255, 255, 255};
    assert(data_form(0x0A, high) == R"({"firmwareVersion":"255.255.255"})");
  }
  puts("ok");
  return 0;
}
'''


def struct_source(name):
    source = (COMPONENT / STRUCTS[name]).read_text()
    match = re.search(r"struct __attribute__\(\(packed\)\) " + name + r" \{.*?\n\};\n", source, re.S)
    assert match, name
    return match.group(0)


def region(file, start_text, end_text):
    source = (COMPONENT / file).read_text()
    start = source.index(start_text)
    return source[start : source.index(end_text, start) + len(end_text)] + "\n"


class AccessoryJsonTests(unittest.TestCase):
    def test_forms(self):
        compiler = shutil.which("c++")
        include = find_arduinojson()
        if compiler is None or include is None:
            self.skipTest("needs a C++ compiler and the ArduinoJson headers")
        source = "#include <cctype>\n#include <cstddef>\n" + PRELUDE
        source += "".join(struct_source(name) for name in STRUCTS)
        source += region("nuki_hub.cpp", "namespace util {", "}  // namespace util")
        source += region("nuki_hub_accessories.cpp", "namespace json_form {", "}  // namespace json_form")
        source += region("nuki_hub_statistics.cpp", "namespace json_form {", "}  // namespace json_form")
        source += region("nuki_hub_door_sensor.cpp", "namespace json_form {", "}  // namespace json_form")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "accessory_test.cpp"
            path.write_text(source + TESTS)
            binary = Path(directory) / "accessory_test"
            build = subprocess.run(
                [compiler, "-std=gnu++20", "-Wall", "-Wextra", "-Werror", "-I", include, str(path), "-o", str(binary)],
                capture_output=True, text=True,
            )
            self.assertEqual(build.returncode, 0, build.stderr[-3000:])
            run = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)


class KeypadDiscovery(unittest.TestCase):
    def test_keypad_sensors_are_announced_and_taken_back(self):
        source = (COMPONENT / "nuki_hub.cpp").read_text()
        table = re.search(r"KEYPAD_INFO_SENSORS\[\] = \{(.*?)\};", source, re.S).group(1)
        names = re.findall(r'"(\w+)"', table)
        self.assertEqual(len(names), 3)
        for name in names:
            self.assertEqual(source.count(f'announce("sensor", "{name}"'), 1, name)
        self.assertIn("for (const char *object : KEYPAD_INFO_SENSORS) {\n      retract(\"sensor\", object);", source)

    def test_keypad_settings(self):
        self.assertEqual(discovery_entities()["keypad_update_pending"],
                         ("binary_sensor", "/keypad/configJson", "NEEDS_KEYPAD"))
        # Every setting the command takes is one keypad/configJson has, in the order of the write
        source = (COMPONENT / "nuki_hub_accessories.cpp").read_text()
        keys = re.findall(r'"(\w+)"', re.search(r"KEYS\[SETTINGS\] = \{(.*?)\};", source, re.S).group(1))
        self.assertEqual(keys, ["ledBrightness", "batteryType", "buttonMode", "lockAction", "nfcMode",
                                "nfcPollingInterval", "theftDetection"])
        for key in keys:
            self.assertIn(f'json["{key}"] = config.{key};', source)
        self.assertIn('"notSupported"', source)


def discovery_entities():
    """object -> (component, topic, needs) of the entities that only read a topic"""
    source = (COMPONENT / "nuki_hub.cpp").read_text()
    table = re.search(r"EXTRA_ENTITIES\[\] = \{(.*?)\n\};", source, re.S).group(1)
    rows = re.findall(r'\{"(\w+)", "(\w+)", "[^"]+", "(/[\w/]+)",\s+(?:nullptr|"[^"]*"),\s+([\w |]+), (?:true|false),', table)
    assert len(rows) == table.count("{\""), "a row of EXTRA_ENTITIES was not understood"
    return {name: (component, topic, needs) for component, name, topic, needs in rows}


class ActivityLogSwitch(unittest.TestCase):
    def test_the_state_is_read_with_the_entry_count(self):
        source = (COMPONENT / "nuki_ble.cpp").read_text()
        read = source[source.index("NukiBle::request_logging_enabled(") :]
        read = read[: read.index("\n}\n")]
        # start index 0, count 0, sort order 1, total count 1
        self.assertIn("payload[8] = {0, 0, 0, 0, 0, 0, 1, 1};", read)
        self.assertIn("Command::RequestLogEntries;", read)
        self.assertIn("CommandType::CommandWithChallengeAndPin;", read)
        constants = (COMPONENT / "nuki_ble_constants.h").read_text()
        for name, number in (("RequestLogEntries", "0x0031"), ("LogEntryCount", "0x0033"), ("EnableLogging", "0x0034")):
            self.assertRegex(constants, rf"\n  {name}\s+= {number},")
        write = source[source.index("NukiBle::enable_logging(") :]
        write = write[: write.index("\n}\n")]
        self.assertIn("Command::EnableLogging;", write)
        self.assertIn("CommandType::CommandWithChallengeAndPin;", write)

    def test_one_switch_for_either_device(self):
        hub = (COMPONENT / "nuki_hub.cpp").read_text()
        self.assertIn('this->publish_("/logEnabled", *enabled ? "1" : "0");', hub)
        self.assertIn('this->subscribe_("/logEnabledAction"', hub)
        # The switch a Smart Lock had before reads the configuration topic: it is taken back
        self.assertNotIn('"loggingEnabled", "Activity log"', (COMPONENT / "nuki_hub_lock.cpp").read_text())
        self.assertIn('retract("switch", "loggingEnabled");', hub)


class DoorSensor(unittest.TestCase):
    def test_command_numbers(self):
        # The write shares its number with the Opener's continuous mode
        source = (COMPONENT / "nuki_ble_constants.h").read_text()
        for name, number in (("SetDoorSensorConfig", "0x0057"), ("ContinuousModeAction", "0x0057"),
                             ("RequestDoorSensorConfig", "0x0058"), ("DoorSensorConfig", "0x0059")):
            self.assertRegex(source, rf"\n  {name}\s+= {number},")

    def test_settings_the_command_takes(self):
        source = (COMPONENT / "nuki_hub_door_sensor.cpp").read_text()
        keys = re.findall(r'"(\w+)"', re.search(r"KEYS\[SETTINGS\] = \{(.*?)\};", source, re.S).group(1))
        self.assertEqual(keys, ["enabled", "doorAjarTimeout", "doorAjarLoggingEnabled",
                                "doorStatusMismatchLoggingEnabled"])
        for key in keys:
            self.assertIn(f'json["{key}"] = config.{key};', source)
        # Read with a challenge alone, written with the PIN, and never tried twice in a row
        protocol = (COMPONENT / "nuki_lock_protocol.cpp").read_text()
        read = protocol[protocol.index("NukiLock::request_door_sensor_config(") :]
        self.assertIn("CommandType::CommandWithChallenge;", read[: read.index("execute_action")])
        write = protocol[protocol.index("NukiLock::set_door_sensor_config(") :]
        self.assertIn("CommandType::CommandWithChallengeAndPin;", write[: write.index("execute_action")])
        query = source[source.index("NukiHubLock::make_door_sensor_config_operation()") :]
        self.assertIn("op.retry = false;", query[: query.index("op.step")])


class ActivityLog(unittest.TestCase):
    def test_entry_types(self):
        lock = (COMPONENT / "nuki_lock_protocol_constants.h").read_text()
        types = dict(re.findall(r"(\w+)\s+= (0x[0-9A-F]{2})", re.search(r"enum class LoggingType : uint8_t \{(.*?)\};", lock, re.S).group(1)))
        self.assertEqual(
            {name: int(value, 16) for name, value in types.items()},
            {"LoggingEnabled": 1, "LockAction": 2, "Calibration": 3, "InitializationRun": 4, "KeypadAction": 5,
             "DoorSensor": 6, "DoorSensorLoggingEnabled": 7, "DoorSensorWarning": 8, "KeypadError": 9,
             "FirmwareUpdate": 10, "ResetToDefaults": 11, "FirmwareUpdateError": 12, "KeypadTheftDetection": 14},
        )
        # Each has its name in the log, none falls through to the number
        for name in types:
            self.assertEqual(lock.count(f'strcpy(str, "{name}");'), 1, name)
        opener = (COMPONENT / "nuki_opener_constants.h").read_text()
        types = dict(re.findall(r"(\w+)\s+= (0x[0-9A-F]{2})", re.search(r"enum class LoggingType : uint8_t \{(.*?)\};", opener, re.S).group(1)))
        self.assertEqual(
            {name: int(value, 16) for name, value in types.items()},
            {"LoggingEnabled": 1, "LockAction": 2, "Calibration": 3, "KeypadAction": 5, "DoorbellRecognition": 6,
             "FirmwareUpdate": 10},
        )
        names = re.search(r"LOGGING_TYPES\[\] = \{(.*?)\};", (COMPONENT / "nuki_hub_opener.cpp").read_text(), re.S).group(1)
        self.assertEqual({name: int(value, 16) for value, name in re.findall(r'\{(0x[0-9A-F]{2}), "(\w+)"\}', names)},
                         {name: int(value, 16) for name, value in types.items()})

    def test_latest_entries_have_sensors(self):
        entities = discovery_entities()
        self.assertEqual(entities["last_firmware_update"], ("sensor", "/info/lastFirmwareUpdateJson", "0"))
        # Only a Smart Lock writes these two, and only with a keypad
        self.assertEqual(entities["keypad_last_theft_detection"],
                         ("sensor", "/keypad/lastTheftDetection", "NEEDS_KEYPAD | NEEDS_LOCK"))
        self.assertEqual(entities["keypad_last_error"],
                         ("sensor", "/keypad/lastErrorJson", "NEEDS_KEYPAD | NEEDS_LOCK"))

    def test_entities_read_topics_that_are_published(self):
        published = "".join(path.read_text() for path in sorted(COMPONENT.glob("nuki_hub*.cpp")))
        for name, (_, topic, _) in discovery_entities().items():
            self.assertTrue(f'("{topic}"' in published, f"{name}: nothing publishes {topic}")


if __name__ == "__main__":
    unittest.main()
