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
    "WifiConfig": "nuki_ble_constants.h",
    "WifiScanEntry": "nuki_ble_constants.h",
    "MqttConfig": "nuki_ble_constants.h",
    "MqttConfigForMigration": "nuki_ble_constants.h",
    "NewMqttConfig": "nuki_ble_constants.h",
    "NewWifiConnection": "nuki_ble_constants.h",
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
    // The lock's own Wi-Fi: serverBridgeId u32, wifiEnabled, wifiExpertSettings u16
    static_assert(sizeof(WifiConfig) == 7);
    static_assert(offsetof(WifiConfig, wifiEnabled) == 4 && offsetof(WifiConfig, wifiExpertSettings) == 5);
    const uint8_t data[] = {0x78, 0x56, 0x34, 0x12, 1, 0x34, 0x12};
    assert(form(json_form::builtin_wifi, received<WifiConfig>(data, sizeof(data))) ==
           R"({"enabled":1,"serverBridgeId":305419896,"expertSettings":4660})");

    // ssid[32], type, signal
    static_assert(sizeof(WifiScanEntry) == 34);
    static_assert(offsetof(WifiScanEntry, type) == 32 && offsetof(WifiScanEntry, signal) == 33);
    uint8_t network[34] = {0};
    memset(network, 's', 32);  // a name that fills the field has no terminator
    network[32] = 3;
    network[33] = 200;
    assert(form(json_form::wifi_scan_entry, received<WifiScanEntry>(network, sizeof(network))) ==
           R"({"ssid":"ssssssssssssssssssssssssssssssss","type":3,"signal":200})");

    // ssid[32], type, passphrase[64]
    static_assert(sizeof(NewWifiConnection) == 97);
    static_assert(offsetof(NewWifiConnection, type) == 32 && offsetof(NewWifiConnection, passphrase) == 33);
  }
  {
    // The lock's own MQTT client as it is read: enabled, hostName[32], userName[32], three switches
    static_assert(sizeof(MqttConfig) == 68);
    static_assert(offsetof(MqttConfig, hostName) == 1 && offsetof(MqttConfig, userName) == 33);
    static_assert(offsetof(MqttConfig, secureConnection) == 65 && offsetof(MqttConfig, lockingEnabled) == 67);
    // For a migration: the same and the password at the end
    static_assert(sizeof(MqttConfigForMigration) == 100);
    static_assert(offsetof(MqttConfigForMigration, lockingEnabled) == 67);
    static_assert(offsetof(MqttConfigForMigration, passphrase) == 68);
    // As it is written: the password in the middle
    static_assert(sizeof(NewMqttConfig) == 100);
    static_assert(offsetof(NewMqttConfig, userName) == 33 && offsetof(NewMqttConfig, passphrase) == 65);
    static_assert(offsetof(NewMqttConfig, secureConnection) == 97 && offsetof(NewMqttConfig, autoDiscovery) == 98);
    static_assert(offsetof(NewMqttConfig, lockingEnabled) == 99);

    MqttConfigForMigration current{};
    current.enabled = 1;
    memset(current.hostName, 0, sizeof(current.hostName));
    memcpy(current.hostName, "broker.example", 14);
    memset(current.userName, 0, sizeof(current.userName));
    memcpy(current.userName, "lock", 4);
    current.secureConnection = 1;
    current.autoDiscovery = 0;
    current.lockingEnabled = 1;
    memset(current.passphrase, 0, sizeof(current.passphrase));
    memcpy(current.passphrase, "old secret", 10);

    // What is published is the form without the password
    MqttConfig read{};
    memcpy(static_cast<void *>(&read), &current, sizeof(read));
    const std::string published = form(json_form::builtin_mqtt, read);
    assert(published == R"({"enabled":1,"hostName":"broker.example","userName":"lock","secureConnection":1,)"
                        R"("autoDiscovery":0,"lockingEnabled":1})");

    // Nothing named: everything is written back as it was, the password too
    const int8_t none[4] = {-1, -1, -1, -1};
    NewMqttConfig same{};
    builtin::merge_mqtt(current, none, false, false, false, same);
    assert(same.enabled == 1 && same.secureConnection == 1 && same.autoDiscovery == 0 && same.lockingEnabled == 1);
    assert(memcmp(same.hostName, current.hostName, 32) == 0 && memcmp(same.userName, current.userName, 32) == 0);
    assert(memcmp(same.passphrase, current.passphrase, 32) == 0);

    // What is named replaces, what is not stays
    JsonDocument command;
    deserializeJson(command, R"({"enabled":"0","autoDiscovery":true,"hostName":"other.example","passphrase":"new"})");
    const int8_t flags[4] = {builtin::flag_of(command["enabled"]), -1, builtin::flag_of(command["autoDiscovery"]), -1};
    NewMqttConfig changed{};
    assert(builtin::text_field(command["hostName"], changed.hostName, sizeof(changed.hostName)));
    assert(builtin::text_field(command["passphrase"], changed.passphrase, sizeof(changed.passphrase)));
    builtin::merge_mqtt(current, flags, true, false, true, changed);
    assert(changed.enabled == 0 && changed.secureConnection == 1 && changed.autoDiscovery == 1);
    assert(changed.lockingEnabled == 1);
    assert(memcmp(changed.hostName, "other.example\0", 14) == 0 && changed.hostName[31] == 0);
    assert(memcmp(changed.userName, current.userName, 32) == 0);
    assert(memcmp(changed.passphrase, "new\0", 4) == 0 && changed.passphrase[31] == 0);
  }
  {
    JsonDocument doc;
    deserializeJson(doc, R"({"one":1,"zero":0,"text1":"1","text0":"0","yes":true,"no":false,"two":2,"word":"on",)"
                         R"("real":1.5,"list":[1],"empty":"","exact":"12345678","long":"123456789"})");
    assert(builtin::flag_of(doc["one"]) == 1 && builtin::flag_of(doc["zero"]) == 0);
    assert(builtin::flag_of(doc["text1"]) == 1 && builtin::flag_of(doc["text0"]) == 0);
    assert(builtin::flag_of(doc["yes"]) == 1 && builtin::flag_of(doc["no"]) == 0);
    for (const char *key : {"two", "word", "real", "list", "empty", "missing"}) {
      assert(builtin::flag_of(doc[key]) == -1);
    }
    uint8_t field[8];
    memset(field, 'x', sizeof(field));
    assert(builtin::text_field(doc["word"], field, sizeof(field)) && memcmp(field, "on\0\0\0\0\0\0", 8) == 0);
    assert(builtin::text_field(doc["exact"], field, sizeof(field)) && memcmp(field, "12345678", 8) == 0);
    assert(builtin::text_field(doc["empty"], field, sizeof(field)) && field[0] == 0 && field[7] == 0);
    // Too long, not a text, not there: refused and the field left alone
    memcpy(field, "12345678", 8);
    assert(!builtin::text_field(doc["long"], field, sizeof(field)));
    assert(!builtin::text_field(doc["one"], field, sizeof(field)));
    assert(!builtin::text_field(doc["missing"], field, sizeof(field)));
    assert(memcmp(field, "12345678", 8) == 0);
  }
  {
    // A document in memory that is overwritten when given back reads like any other,
    // also once it has grown
    builtin::WipingAllocator memory;
    {
      JsonDocument doc(&memory);
      std::string text = R"({"action":"connectWifi","ssid":"home","passphrase":"correct horse battery staple","list":[)";
      for (int i = 0; i < 300; i++) {
        text += std::to_string(i) + ",";
      }
      text += "0]}";
      assert(!deserializeJson(doc, text));
      assert(strcmp(doc["passphrase"] | "", "correct horse battery staple") == 0);
      assert(doc["list"].size() == 301 && doc["list"][299] == 299);
      doc.shrinkToFit();
      assert(strcmp(doc["ssid"] | "", "home") == 0 && doc["list"][150] == 150);
    }
    void *block = memory.allocate(16);
    memset(block, 'p', 16);
    void *grown = memory.reallocate(block, 64);
    assert(grown != nullptr && memcmp(grown, "pppppppppppppppp", 16) == 0);
    void *shrunk = memory.reallocate(grown, 4);
    assert(shrunk != nullptr && memcmp(shrunk, "pppp", 4) == 0);
    memory.deallocate(shrunk);
    memory.deallocate(nullptr);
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
        source += region("nuki_ble_utils.cpp", "void wipe(", "\n}\n")
        source += region("nuki_hub_builtin.cpp", "namespace json_form {", "}  // namespace json_form")
        source += region("nuki_hub_builtin.cpp", "namespace builtin {", "}  // namespace builtin")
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
    rows = re.findall(
        r'\{"(\w+)", "(\w+)", "[^"]+", "(/[\w/]+)",\s+(?:nullptr|"(?:[^"\\]|\\.)*"),\s+([\w |]+),\s+(?:true|false),', table
    )
    assert len(rows) == table.count("\n    {\""), "a row of EXTRA_ENTITIES was not understood"
    return {name: (component, topic, needs) for component, name, topic, needs in rows}


class Statistics(unittest.TestCase):
    def test_sensors(self):
        entities = discovery_entities()
        for name in ("lock_action_count", "unlatch_count", "unexpected_reboots", "last_reboot"):
            self.assertEqual(entities[name], ("sensor", "/statistics/generalJson", "NEEDS_LOCK"))
        for name in ("daily_lock_actions", "daily_average_temperature"):
            self.assertEqual(entities[name], ("sensor", "/statistics/dailyJson", "NEEDS_LOCK"))
        self.assertEqual(entities["keypad_fingerprints"], ("sensor", "/keypad/fingerprintsJson", "NEEDS_KEYPAD"))

    def test_sensors_read_fields_that_are_published(self):
        hub = (COMPONENT / "nuki_hub.cpp").read_text()
        table = re.search(r"EXTRA_ENTITIES\[\] = \{(.*?)\n\};", hub, re.S).group(1)
        forms = "".join(path.read_text() for path in sorted(COMPONENT.glob("nuki_hub*.cpp")))
        fields = re.findall(r"value_json(?:\[0\])?\.(\w+)|last\)\.(\w+)", table)
        self.assertGreater(len(fields), 10)
        for direct, of_last in fields:
            self.assertIn(f'json["{direct or of_last}"] = ', forms)
        # The day the two daily sensors show is found by its date, not by its place in the list
        self.assertEqual(table.count("(value_json | sort(attribute='date') | last)."), 2)
        self.assertIn('json["date"] = date;', forms)


class BuiltinNetwork(unittest.TestCase):
    def test_command_numbers(self):
        source = (COMPONENT / "nuki_ble_constants.h").read_text()
        for name, number in (("ScanWifi", "0x0080"), ("WifiScanEntry", "0x0081"), ("ConnectWifi", "0x0082"),
                             ("ReadWifiConfig", "0x0085"), ("WifiConfig", "0x0086"), ("SetWifiConfig", "0x0087"),
                             ("RequestMqttConfig", "0x008B"), ("MqttConfig", "0x008C"), ("SetMqttConfig", "0x008D"),
                             ("RequestMqttConfigForMigration", "0x008E"), ("MqttConfigForMigration", "0x008F")):
            self.assertRegex(source, rf"\n  {name}\s+= {number},")

    def test_entities(self):
        entities = discovery_entities()
        self.assertEqual(entities["builtin_mqtt_host"],
                         ("sensor", "/builtin/mqttJson", "NEEDS_BUILTIN_NETWORK | NEEDS_LOCK"))
        self.assertEqual(entities["builtin_wifi_scan"],
                         ("button", "/builtin/action", "NEEDS_BUILTIN_NETWORK | NEEDS_LOCK"))

    def test_no_password_is_published_or_logged(self):
        hub = (COMPONENT / "nuki_hub_builtin.cpp").read_text()
        # Read from the command, never written to a document that is published
        self.assertNotRegex(hub, r'\["passphrase"\]\s*=[^=]')
        for line in hub.splitlines():
            if "ESP_LOG" in line:
                self.assertNotRegex(line, r"payload|passphrase|connection|mqtt\b", line)
        # The first thing done with a command is to take it off the broker
        handler = hub[hub.index("void NukiHubLock::handle_builtin_action_(") :]
        self.assertLess(handler.index('this->publish_("/builtin/action", "--");'), handler.index("deserializeJson"))
        self.assertIn("builtin::WipingAllocator memory;\n    JsonDocument json(&memory);", handler)
        self.assertIn("wipe(memory, block->size);", hub)
        # The Bluetooth layer does not print it either, and does not dump the traffic that carries it
        for file in ("nuki_lock_protocol_utils.cpp", "nuki_lock_protocol.cpp", "nuki_ble.cpp"):
            self.assertNotRegex((COMPONENT / file).read_text(), r'ESP_LOG\w\([^\n]*passphrase[^\n]*%')
        protocol = (COMPONENT / "nuki_lock_protocol.cpp").read_text()
        for function in ("connect_wifi", "request_mqtt_config_for_migration", "set_mqtt_config"):
            body = protocol[protocol.index(f"CmdResult NukiLock::{function}(") :]
            body = body[: body.index("\n}\n")]
            self.assertIn("this->hush_(true);", body, function)
            self.assertIn("this->hush_(false);", body, function)
            self.assertIn("wipe(", body, function)

    def test_one_refusal_ends_the_asking(self):
        hub = (COMPONENT / "nuki_hub_builtin.cpp").read_text()
        query = hub[hub.index("Operation NukiHubLock::make_builtin_network_operation()") :]
        query = query[: query.index("\n}\n")]
        self.assertIn("if (!this->builtin_network_supported_) {\n    return op;", query)
        self.assertIn("op.retry = false;", query)
        self.assertIn("this->builtin_network_supported_ = false;", query)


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
        for name, (component, topic, _) in discovery_entities().items():
            if component == "button":
                self.assertTrue(f'subscribe_("{topic}"' in published, f"{name}: nothing listens on {topic}")
            else:
                self.assertTrue(f'publish_json_("{topic}"' in published or f'publish_("{topic}"' in published,
                                f"{name}: nothing publishes {topic}")


if __name__ == "__main__":
    unittest.main()
