"""The YAML keys of the switch, number and select platforms against the settings the
devices have: every key must name a setting of the right kind, with the same limits.
Settings outside the configuration topics (those of a Keypad 2, ...) go by their entity name."""
import ast
import re
import unittest
from pathlib import Path

COMPONENT = Path(__file__).resolve().parent.parent / "components" / "nuki_hub"


def python_table(file, name):
    source = (COMPONENT / file).read_text()
    return ast.literal_eval(re.search(name + r" = (\{.*?\n\})", source, re.S).group(1))


def device_settings(file):
    """key -> ("switch" | "select" | (min, max)) from discovery_settings() of a device"""
    source = (COMPONENT / file).read_text()
    body = source[source.index("::discovery_settings() const {") :]
    body = body[: body.index("\n}\n")]
    settings = {}
    for key, low, high, options in re.findall(r'\{"(\w+)", "[^"]*", (?:true|false), (-?\d+), (-?\d+)(, \w+\(\w*\))?\}', body):
        if options:
            settings[key] = "select"
        elif low == high:
            settings[key] = "switch"
        else:
            settings[key] = (int(low), int(high))
    return settings


def extra_settings(file, owner):
    """entity name -> (kind, JSON key, state topic, command topic, needs) from extra_settings() of a class"""
    source = (COMPONENT / file).read_text()
    body = source[source.index(owner + "::extra_settings() const {") :]
    body = body[: body.index("\n}\n")]
    rows = re.findall(
        r'\{"(\w*)", "[^"]*", false, (-?\d+), (-?\d+), \{\}, "(\w+)", "(/[\w/]+)", "(/[\w/]+)", ([\w |]+), (?:true|false)',
        body,
    )
    assert len(rows) == body.count('{"'), f"a row of {owner}::extra_settings() was not understood"
    return {
        name: ("switch" if low == high else (int(low), int(high)), key, state, command, needs)
        for key, low, high, name, state, command, needs in rows
    }


class SettingTables(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lock = device_settings("nuki_hub_lock.cpp")
        cls.opener = device_settings("nuki_hub_opener.cpp")
        # Of either device
        cls.extra = extra_settings("nuki_hub_accessories.cpp", "NukiHubComponent")

    def kinds(self, key):
        kinds = [table[key] for table in (self.lock, self.opener) if key in table]
        return kinds + [self.extra[key][0]] if key in self.extra else kinds

    def test_extra_settings(self):
        self.assertEqual(
            self.extra,
            {
                "keypad_led_brightness": ((0, 5), "ledBrightness", "/keypad/configJson", "/keypad/configAction", "NEEDS_KEYPAD"),
                "keypad_battery_type": ((0, 2), "batteryType", "/keypad/configJson", "/keypad/configAction", "NEEDS_KEYPAD"),
                "keypad_button_mode": ((0, 1), "buttonMode", "/keypad/configJson", "/keypad/configAction", "NEEDS_KEYPAD"),
                "keypad_lock_action": ((0, 4), "lockAction", "/keypad/configJson", "/keypad/configAction", "NEEDS_KEYPAD"),
                "keypad_theft_detection": ("switch", "theftDetection", "/keypad/configJson", "/keypad/configAction", "NEEDS_KEYPAD"),
            },
        )
        # An entity name that is also a key of the configuration topics would be found there first
        self.assertEqual(set(self.extra) & (set(self.lock) | set(self.opener)), set())

    def test_tables_were_read(self):
        self.assertGreater(len(self.lock), 30)
        self.assertGreater(len(self.opener), 15)

    def test_switches(self):
        for name, key in python_table("switch.py", "SETTINGS").items():
            self.assertTrue(self.kinds(key), f"{name}: no device has {key}")
            self.assertEqual(set(self.kinds(key)), {"switch"}, name)

    def test_selects(self):
        for name, key in python_table("select.py", "SETTINGS").items():
            self.assertTrue(self.kinds(key), f"{name}: no device has {key}")
            self.assertEqual(set(self.kinds(key)), {"select"}, name)

    def test_numbers(self):
        for name, (key, low, high) in python_table("number.py", "SETTINGS").items():
            self.assertTrue(self.kinds(key), f"{name}: no device has {key}")
            self.assertEqual(set(self.kinds(key)), {(low, high)}, name)

    def test_every_lock_setting_has_an_entity(self):
        named = set(python_table("switch.py", "SETTINGS").values())
        named |= set(python_table("select.py", "SETTINGS").values())
        named |= {key for key, _, _ in python_table("number.py", "SETTINGS").values()}
        self.assertEqual(set(self.lock) - named, set())
        self.assertEqual(set(self.opener) - named, set())
        self.assertEqual(set(self.extra) - named, set())


if __name__ == "__main__":
    unittest.main()
