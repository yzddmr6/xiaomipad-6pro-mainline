#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Read two liuqin snapshots around a manually initiated suspend.

Run 'snapshot' on the tablet before and after suspend, redirecting stdout to
separate files. Run 'check BEFORE AFTER' on either machine. This tool neither
initiates suspend nor writes to sysfs. Link state does not imply Internet access.
"""
import argparse
import hashlib
import json
import math
import re
import sys
import time
from pathlib import Path


def read(path):
    try:
        return path.read_text(encoding="ascii").strip()
    except (OSError, UnicodeError):
        return ""


def integer(path):
    try:
        return int(read(path))
    except ValueError:
        return None


def identity(path):
    try:
        return path.stat().st_ino
    except OSError:
        return None


def points_to(link, target):
    try:
        return link.is_symlink() and link.samefile(target)
    except OSError:
        return False


def cpu_maps(thermal):
    """Count only correct pairs of trip index and frequency domain."""
    expected = {}
    for cpu in range(8):
        suffixes = ("",) if cpu < 4 else ("-bottom", "-top")
        if cpu == 7:
            suffixes += ("-middle",)
        for suffix in suffixes:
            domain = 0 if cpu < 4 else 4 if cpu < 7 else 7
            expected[f"cpu{cpu}{suffix}-thermal"] = f"cpufreq-cpu{domain}"

    zones = links = valid = 0
    for zone in thermal.glob("thermal_zone*"):
        name = read(zone / "type")
        if not re.fullmatch(r"cpu[0-7](?:-[a-z]+)?-thermal", name):
            continue
        zones += 1
        target = expected.pop(name, None)
        bindings = []
        for link in zone.glob("cdev*"):
            if link.is_symlink() and re.fullmatch(r"cdev[0-9]+", link.name):
                links += 1
                trip = integer(zone / f"{link.name}_trip_point")
                if read(link / "type") == target:
                    bindings.append(trip)
        if len(bindings) == 2 and set(bindings) == {0, 1}:
            valid += 1
    return {"zones": zones, "links": links, "valid": valid}


def clocks():
    return time.clock_gettime_ns(time.CLOCK_BOOTTIME), time.monotonic_ns()


def snapshot(root=Path("/")):
    classes = root / "sys/class"
    thermal = classes / "thermal"
    power = root / "sys/power"
    stats = power / "suspend_stats"
    boot = read(root / "proc/sys/kernel/random/boot_id")
    tag = hashlib.sha256(("liuqin-suspend:" + boot).encode()).hexdigest()[:32] if boot else None
    mode = re.search(r"\[(s2idle|shallow|deep)\]", read(power / "mem_sleep"))
    initial = integer(stats / "success"), integer(stats / "fail")
    devices = [p for p in thermal.glob("cooling_device*") if read(p / "type") == "ath11k_thermal"]
    phys = list((classes / "ieee80211").glob("phy*"))
    sensors = [h for h in (classes / "hwmon").glob("hwmon*") if read(h / "name") == "ath11k_hwmon"]
    # Identify the radio through the hwmon parent even when its cooling link is missing.
    radios = [phy for phy in phys if any(points_to(h / "device", phy) for h in sensors)]
    phy = radios[0] if len(radios) == 1 else None
    if not radios and len(phys) == 1 and not any((h / "device").is_symlink() for h in sensors):
        phy = phys[0]
    cdev = devices[0] if len(devices) == 1 else None
    sensor = sensors[0] if len(sensors) == 1 else None
    connected = phy is not None and any(
        points_to(net / "phy80211", phy) and read(net / "carrier") == "1"
        and read(net / "operstate") == "up" for net in (classes / "net").iterdir()
    )
    row = {
        "schema": 1, "boot": tag, "mode": mode.group(1) if mode else None,
        "success": initial[0], "fail": initial[1],
        "phy": identity(phy) if phy else None, "connected": connected,
        "cdev": identity(cdev) if cdev else None,
        "linked": bool(phy and cdev and points_to(phy / "cooling_device", cdev)),
        "current": integer(cdev / "cur_state") if cdev else None,
        "maximum": integer(cdev / "max_state") if cdev else None,
        "hwmon": identity(sensor) if sensor else None,
        "temperature_mc": integer(sensor / "temp1_input") if sensor else None,
        "cpu": cpu_maps(thermal),
    }
    row["boottime_ns"], row["monotonic_ns"] = clocks()
    row["consistent"] = initial == (integer(stats / "success"), integer(stats / "fail"))
    return row


def nonnegative(value):
    return type(value) is int and value >= 0


def check(before, after, cpu=False, min_sleep=0):
    errors = []
    for phase, row in (("before", before), ("after", after)):
        if not isinstance(row, dict) or type(row.get("schema")) is not int or row["schema"] != 1:
            raise ValueError
        if not all(nonnegative(row.get(key)) for key in ("boottime_ns", "monotonic_ns", "success", "fail")):
            raise ValueError
        if not isinstance(row.get("boot"), str) or not re.fullmatch("[0-9a-f]{32}", row["boot"]):
            raise ValueError
        if row.get("consistent") is not True:
            errors.append(phase + ".unstable_snapshot")
        if row.get("mode") not in ("s2idle", "shallow", "deep"):
            errors.append(phase + ".mode")
        for key in ("phy", "cdev", "hwmon"):
            if not nonnegative(row.get(key)) or not row[key]:
                errors.append(phase + "." + key)
        for key in ("connected", "linked"):
            if row.get(key) is not True:
                errors.append(phase + "." + key)
        if not (nonnegative(row.get("current")) and type(row.get("maximum")) is int
                and row["maximum"] == 100 and row["current"] <= row["maximum"]):
            errors.append(phase + ".cooling_state")
        if type(row.get("temperature_mc")) is not int or not -100000 <= row["temperature_mc"] <= 150000:
            errors.append(phase + ".temperature")
        if cpu and row.get("cpu") != {"zones": 13, "links": 26, "valid": 13}:
            errors.append(phase + ".cpu_maps")
    if before["boot"] != after["boot"]:
        return {"ok": False, "errors": errors + ["reboot"]}
    for key in ("phy", "cdev", "hwmon", "mode"):
        if before.get(key) != after.get(key):
            errors.append(key + ".changed")
    if after["success"] - before["success"] != 1:
        errors.append("suspend_count")
    if after["fail"] != before["fail"]:
        errors.append("suspend_failures")
    elapsed = after["boottime_ns"] - before["boottime_ns"]
    awake = after["monotonic_ns"] - before["monotonic_ns"]
    slept = (elapsed - awake) / 1e9
    if awake <= 0 or slept <= 0 or slept < min_sleep:
        errors.append("sleep_duration")
    return {"ok": not errors, "errors": errors, "suspended_s": round(slept, 3)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    commands.add_parser("snapshot")
    compare = commands.add_parser("check")
    compare.add_argument("before", type=Path)
    compare.add_argument("after", type=Path)
    compare.add_argument("--cpu", action="store_true", help="require 13 CPU zones and 26 matching links")
    compare.add_argument("--min-sleep", type=float, default=0, metavar="SECONDS")
    args = parser.parse_args()
    try:
        if args.action == "snapshot":
            print(json.dumps(snapshot(), sort_keys=True))
            return 0
        if not math.isfinite(args.min_sleep) or args.min_sleep < 0:
            raise ValueError
        result = check(json.loads(args.before.read_text()), json.loads(args.after.read_text()),
                       args.cpu, args.min_sleep)
    except (OSError, ValueError, AttributeError):
        print(json.dumps({"ok": False, "errors": ["missing_or_invalid_input"]}))
        return 2
    print(json.dumps(result, sort_keys=True))
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
