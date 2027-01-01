#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Summarize retained boot journals without printing messages or identifiers."""

import argparse
import json
from pathlib import Path
import re
import subprocess


# systemd sd-messages.h, stable event IDs independent of the UI language.
STARTING = '7d4958e842da4a758f6c1cdc7b36dcc5'
STARTED = '39f53479d3a045ac8e11786248231fbf'
SHUTDOWN = '98268866d1d54a499c4e98921d93bc40'
SYSTEM = {'gdm.service': 'gdm', 'gdm3.service': 'gdm', 'liuqin-slpi.service': 'slpi'}
GREETER = {'org.gnome.Shell@gdm.service': 'shell',
           'gnome-session-manager@gnome-login.service': 'session'}
STOPPING = ('shutdown.target', 'reboot.target', 'poweroff.target', 'halt.target')


def journal(*args):
    return subprocess.check_output(
        ['journalctl', '--no-pager', '-q', '-o', 'json', *args],
        text=True, stderr=subprocess.PIPE, timeout=30)


def stages(events):
    times = {}
    for entry in events:
        event = entry.get('MESSAGE_ID')
        system = entry.get('_PID') == '1'
        unit = entry.get('UNIT' if system else 'USER_UNIT')
        if event == SHUTDOWN and entry.get('_COMM') == 'systemd-logind':
            key = 'shutdown'
        elif event not in (STARTING, STARTED) or entry.get('_COMM') != 'systemd':
            continue
        elif system and unit in STOPPING:
            key = 'shutdown'
        else:
            name = (SYSTEM if system else GREETER).get(unit)
            if not name:
                continue
            key = name + ('_starting' if event == STARTING else '_started')
        stamp = int(entry['__MONOTONIC_TIMESTAMP'])
        times[key] = min(stamp, times.get(key, stamp))
    return times


def summarize(boot_id, current):
    # The last retained timestamp is a lower bound, even after an abrupt reset.
    fields = '--output-fields=MESSAGE_ID,UNIT,USER_UNIT,_PID,_COMM'
    tail = json.loads(journal('-b', boot_id, '-n', '1', fields))
    records = journal('-b', boot_id, fields, 'MESSAGE_ID=' + STARTING,
                      'MESSAGE_ID=' + STARTED, 'MESSAGE_ID=' + SHUTDOWN)
    times = stages(map(json.loads, records.splitlines()))
    last = int(tail['__MONOTONIC_TIMESTAMP'])
    if boot_id == current:
        status = 'current'
    elif 'shutdown' in times:
        status = 'shutdown-recorded'
    elif 'shell_started' in times or 'session_started' in times:
        status = 'greeter-unit-started'
    elif 'gdm_started' not in times:
        status = 'no-gdm-started-record'
    elif last < 40_000_000 and last >= max(times.values()):
        status = 'short-after-gdm'
    else:
        status = 'inconclusive'
    return {'status': status, 'last_ms': last // 1000,
            'stages_ms': {key: value // 1000 for key, value in times.items()}}


def report(count, current):
    listing = json.loads(journal('--list-boots', '-n', str(count)))
    if not listing:
        raise ValueError('no boots')
    rows = []
    for item in listing:
        boot_id = item['boot_id']
        if not re.fullmatch('[a-f0-9]{32}', boot_id):
            raise ValueError('invalid boot ID')
        rows.append({'index': int(item['index']), **summarize(boot_id, current)})
    return {'boots': rows, 'short_after_gdm': sum(r['status'] == 'short-after-gdm' for r in rows)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--boots', type=int, default=10, help='recent boots, including current (1-30)')
    args = parser.parse_args()
    if not 1 <= args.boots <= 30:
        parser.error('--boots must be between 1 and 30')
    try:
        current = Path('/proc/sys/kernel/random/boot_id').read_text().strip().replace('-', '')
        if not re.fullmatch('[a-f0-9]{32}', current):
            raise ValueError('invalid current boot ID')
        print(json.dumps(report(args.boots, current), indent=2))
    except (OSError, subprocess.SubprocessError, ValueError, KeyError, TypeError):
        raise SystemExit('Cannot read boot records. Check system journal access and retention.') from None


if __name__ == '__main__':
    main()
