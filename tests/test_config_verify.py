"""The read-back check of a settings write, compiled for the host with a fake component.

Run with: python3 -m unittest discover -s tests -v
Needs a C++ compiler and the ArduinoJson headers, see test_nuki_hub_util.py.
"""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_nuki_hub_util import find_arduinojson

ROOT = Path(__file__).resolve().parents[1]

PRELUDE = r'''
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <ArduinoJson.h>
#define ESP_LOGW(...) ((void) 0)

namespace esphome::nuki_hub {
inline ArduinoJson::Allocator *json_memory() { return ArduinoJson::detail::DefaultAllocator::instance(); }
namespace util {
void date_time(char *out, int year, int month, int day, int hour, int minute, int second);
void time_of_day(char *out, int hour, int minute);
void weekdays_to_json(uint8_t weekdays, JsonArray array);
uint8_t weekdays_from_json(JsonVariantConst value);
std::string fixed_string(const uint8_t *data, size_t size);
bool parse_date_time(const std::string &text, uint16_t *out);
bool parse_time_of_day(const std::string &text, uint8_t *out);
std::string as_text(JsonVariantConst value);
bool is_number(const std::string &text);
std::string request_id(const std::string &payload);
bool same_setting(const std::string &written, const std::string &read);
}  // namespace util

class NukiHubComponent {
 public:
  using SettingTexts = std::vector<std::pair<std::string, std::string>>;
  void begin_config_verify_(std::shared_ptr<JsonDocument> result, const SettingTexts &expected);
  void check_config_verify_(JsonObjectConst json);
  void finish_config_verify_();
  std::shared_ptr<JsonDocument> config_verify_result_;
  SettingTexts config_verify_expected_;

  void set_timeout(const char *, uint32_t, std::function<void()> &&callback) { timeout = std::move(callback); }
  void cancel_timeout(const char *) { timeout = nullptr; }
  bool publish_json_(const char *suffix, JsonDocument &doc) {
    assert(strcmp(suffix, "/configuration/commandResult") == 0);
    published.clear();
    serializeJson(doc, published);
    publishes++;
    return true;
  }
  std::function<void()> timeout;
  std::string published;
  int publishes = 0;
};
'''

TESTS = r'''
}  // namespace esphome::nuki_hub

using namespace esphome::nuki_hub;

static std::shared_ptr<JsonDocument> parse(const char *text) {
  auto doc = std::make_shared<JsonDocument>();
  assert(!deserializeJson(*doc, text));
  return doc;
}

int main() {
  // The device kept one setting and not the other
  {
    NukiHubComponent hub;
    hub.begin_config_verify_(parse(R"({"requestId":"7","advertisingMode":"success","ledEnabled":"success"})"),
                             {{"advertisingMode", "Normal"}, {"ledEnabled", "0"}});
    assert(hub.publishes == 0 && hub.timeout);
    hub.check_config_verify_(parse(R"({"advertisingMode":"Automatic","ledEnabled":0})")->as<JsonObjectConst>());
    assert(hub.publishes == 0);
    hub.finish_config_verify_();
    assert(hub.publishes == 1 && !hub.timeout);
    assert(hub.published ==
           R"({"requestId":"7","advertisingMode":"notApplied","ledEnabled":"success","general":"success"})");
    // Only once
    hub.finish_config_verify_();
    assert(hub.publishes == 1);
  }
  // Nothing was kept: no change. The two configs arrive one after the other.
  {
    NukiHubComponent hub;
    hub.begin_config_verify_(parse(R"({"advertisingMode":"success","lockNgoTimeout":"success"})"),
                             {{"advertisingMode", "Slow"}, {"lockNgoTimeout", "20"}});
    hub.check_config_verify_(parse(R"({"advertisingMode":"Automatic"})")->as<JsonObjectConst>());
    hub.check_config_verify_(parse(R"({"lockNgoTimeout":15})")->as<JsonObjectConst>());
    hub.finish_config_verify_();
    assert(hub.published == R"({"advertisingMode":"notApplied","lockNgoTimeout":"notApplied","general":"noChange"})");
  }
  // A write that failed, a value that was refused and the two commands are not compared
  {
    NukiHubComponent hub;
    hub.begin_config_verify_(
        parse(R"({"ledEnabled":"timeOut","ledBrightness":"invalidValue","rebootNuki":"success","name":"success"})"),
        {{"ledEnabled", "1"}, {"ledBrightness", "9"}, {"rebootNuki", "1"}, {"name", "Front"}});
    assert(hub.config_verify_expected_.size() == 1);
    hub.check_config_verify_(
        parse(R"({"ledEnabled":0,"ledBrightness":2,"rebootNuki":0,"name":"Front"})")->as<JsonObjectConst>());
    hub.finish_config_verify_();
    assert(hub.published == R"({"ledEnabled":"timeOut","ledBrightness":"invalidValue","rebootNuki":"success",)"
                            R"("name":"success","general":"success"})");
  }
  // Nothing succeeded: answered at once, without a read
  {
    NukiHubComponent hub;
    hub.begin_config_verify_(parse(R"({"ledEnabled":"timeOut"})"), {{"ledEnabled", "1"}});
    assert(hub.publishes == 1 && !hub.timeout);
    assert(hub.published == R"({"ledEnabled":"timeOut","general":"noChange"})");
  }
  // The configuration cannot be read: answered by the timeout, as the device answered
  {
    NukiHubComponent hub;
    hub.begin_config_verify_(parse(R"({"ledEnabled":"success"})"), {{"ledEnabled", "1"}});
    assert(hub.publishes == 0 && hub.timeout);
    auto fire = hub.timeout;
    fire();
    assert(hub.published == R"({"ledEnabled":"success","general":"success"})");
  }
  // A second command while the first waits: the first is answered first
  {
    NukiHubComponent hub;
    hub.begin_config_verify_(parse(R"({"requestId":"1","ledEnabled":"success"})"), {{"ledEnabled", "1"}});
    hub.begin_config_verify_(parse(R"({"requestId":"2","dstMode":"success"})"), {{"dstMode", "1"}});
    assert(hub.publishes == 1);
    assert(hub.published == R"({"requestId":"1","ledEnabled":"success","general":"success"})");
    hub.check_config_verify_(parse(R"({"ledEnabled":0,"dstMode":1})")->as<JsonObjectConst>());
    hub.finish_config_verify_();
    assert(hub.published == R"({"requestId":"2","dstMode":"success","general":"success"})");
  }
  puts("ok");
  return 0;
}
'''


class ConfigVerifyTests(unittest.TestCase):
    def test_read_back(self):
        compiler = shutil.which("c++")
        include = find_arduinojson()
        if compiler is None or include is None:
            self.skipTest("needs a C++ compiler and the ArduinoJson headers")
        source = (ROOT / "components/nuki_hub/nuki_hub.cpp").read_text()
        start = source.index("void NukiHubComponent::begin_config_verify_(")
        end = source.index("bool NukiHubComponent::publish_json_(", start)
        util_start = source.index("namespace util {")
        util_end = source.index("}  // namespace util", util_start) + len("}  // namespace util")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "verify_test.cpp"
            path.write_text(
                PRELUDE + source[start:end] + source[util_start:util_end] + TESTS
            )
            binary = Path(directory) / "verify_test"
            build = subprocess.run(
                [compiler, "-std=gnu++20", "-Wall", "-Wextra", "-Werror", "-I", include, str(path), "-o", str(binary)],
                capture_output=True, text=True,
            )
            self.assertEqual(build.returncode, 0, build.stderr[-3000:])
            run = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == "__main__":
    unittest.main()
