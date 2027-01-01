#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Device-free sysfs fixtures for tools/liuqin-suspend-check.py."""
import importlib.util
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

tool = Path(__file__).resolve().parents[1] / "tools/liuqin-suspend-check.py"
spec = importlib.util.spec_from_file_location("suspend_check", tool)
app = importlib.util.module_from_spec(spec)
spec.loader.exec_module(app)


def write(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(str(value) + "\n")


class TestSuspend(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.power = self.root / "sys/power"
        self.classes = self.root / "sys/class"
        self.net = self.classes / "net/wlp1s0"
        self.phy = self.classes / "ieee80211/phy0"
        self.thermal = self.classes / "thermal"
        self.cool = self.thermal / "cooling_device4"
        self.hwmon = self.classes / "hwmon/hwmon3"
        self.phy.mkdir(parents=True)
        write(self.root / "proc/sys/kernel/random/boot_id", "private-boot-id")
        write(self.power / "mem_sleep", "[s2idle] deep")
        write(self.power / "suspend_stats/success", 3)
        write(self.power / "suspend_stats/fail", 1)
        write(self.net / "address", "private-address")
        write(self.net / "carrier", 1)
        write(self.net / "operstate", "up")
        (self.net / "phy80211").symlink_to(self.phy)
        write(self.cool / "type", "ath11k_thermal")
        write(self.cool / "cur_state", 0)
        write(self.cool / "max_state", 100)
        (self.phy / "cooling_device").symlink_to(self.cool)
        write(self.hwmon / "name", "ath11k_hwmon")
        write(self.hwmon / "temp1_input", 33000)
        (self.hwmon / "device").symlink_to(self.phy)
        zone = 0
        for cpu, count, cluster in zip(range(8), [1, 1, 1, 1, 2, 2, 2, 3], [0, 0, 0, 0, 4, 4, 4, 7]):
            freq = self.thermal / f"cooling_device{cluster + 10}"
            write(freq / "type", f"cpufreq-cpu{cluster}")
            for part in ([""] if count == 1 else ["-top", "-bottom", "-middle"][:count]):
                path = self.thermal / f"thermal_zone{zone}"
                write(path / "type", f"cpu{cpu}{part}-thermal")
                for trip in range(2):
                    (path / f"cdev{trip}").symlink_to(freq)
                    write(path / f"cdev{trip}_trip_point", trip)
                zone += 1
        self.before = self.take(10, 9)
        write(self.power / "suspend_stats/success", 4)

    def take(self, boot=59, awake=13):
        with patch.object(app, "clocks", return_value=(boot * 10**9, awake * 10**9)):
            return app.snapshot(self.root)

    def test_valid_and_private(self):
        after = self.take()
        self.assertEqual(app.check(self.before, after, True, 35),
                         {"ok": True, "errors": [], "suspended_s": 45})
        for item in ("private-", "wlp1s0", self.root.name):
            self.assertNotIn(item, json.dumps(after))

    def test_radio(self):
        write(self.net / "carrier", 0)
        write(self.hwmon / "temp1_input", "unavailable")
        (self.phy / "cooling_device").unlink()
        (self.phy / "cooling_device").symlink_to(self.thermal / "cooling_device10")
        errors = app.check(self.before, self.take())["errors"]
        for reason in ("after.connected", "after.linked", "after.temperature"):
            self.assertIn(reason, errors)
        write(self.cool / "type", "unrelated")
        self.assertIn("after.cdev", app.check(self.before, self.take())["errors"])

    def test_match_network_to_radio(self):
        other = self.classes / "ieee80211/phy1"
        other.mkdir()
        (self.net / "phy80211").unlink()
        (self.net / "phy80211").symlink_to(other)
        self.assertIn("after.connected", app.check(self.before, self.take())["errors"])
        (self.hwmon / "device").unlink()
        (self.hwmon / "device").symlink_to(other)
        self.assertIn("phy.changed", app.check(self.before, self.take())["errors"])

    def test_cpu_binding(self):
        for path, invalid in (("thermal_zone2/cdev1_trip_point", 0),
                              ("cooling_device14/type", "cpufreq-cpu7"),
                              ("thermal_zone5/type", "cpu0-thermal")):
            node = self.thermal / path
            original = node.read_text()
            write(node, invalid)
            bad = self.take()
            self.assertTrue(app.check(self.before, bad)["ok"])
            self.assertIn("after.cpu_maps", app.check(self.before, bad, True)["errors"])
            node.write_text(original)

    def test_reject_invalid_pairs(self):
        after = self.take()
        for key, value in (("boot", "0" * 32), ("success", 3), ("success", 5),
                           ("fail", 2), ("cdev", 0), ("hwmon", None), ("linked", 1),
                           ("phy", 0), ("current", 101), ("maximum", False), ("mode", "deep"),
                           ("consistent", False), ("boottime_ns", 1)):
            with self.subTest(key=key):
                self.assertFalse(app.check(self.before, dict(after, **{key: value}))["ok"])
        self.assertFalse(app.check(self.before, after, min_sleep=46)["ok"])
        self.assertFalse(app.check(after, self.before)["ok"])
        with self.assertRaises(ValueError):
            app.check(self.before, dict(after, success=None))

    def test_cli(self):
        a, b = self.root / "a", self.root / "b"
        a.write_text(json.dumps(self.before))
        for text, code in ((json.dumps(self.take()), 0), (a.read_text(), 1), ("bad input", 2)):
            b.write_text(text)
            p = subprocess.run([sys.executable, "-B", tool, "check", a, b, "--cpu"],
                               text=True, capture_output=True)
            self.assertEqual(p.returncode, code, p.stderr)
            self.assertIs(json.loads(p.stdout)["ok"], code == 0)


if __name__ == "__main__":
    unittest.main()
