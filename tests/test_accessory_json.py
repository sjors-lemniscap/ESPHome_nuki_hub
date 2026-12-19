"""Host test for what is published about a Keypad 2 and of the lock's statistics: the records
as the device sends them (sizes and offsets of the packed structs) and their JSON forms.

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
    "FingerprintEntry": "nuki_accessories.h",
    "GeneralStatistics": "nuki_ble_constants.h",
    "DailyStatistics": "nuki_ble_constants.h",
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


if __name__ == "__main__":
    unittest.main()
