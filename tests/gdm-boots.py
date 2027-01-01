#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Replay synthetic systemd records without reading the host journal."""

import json
from pathlib import Path
import runpy
import subprocess
from unittest.mock import patch


tool = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'tools/liuqin-gdm-boots.py'))
starting = tool['STARTING']
started = tool['STARTED']
shutdown = tool['SHUTDOWN']


def unit(name, t, event=started, user=False):
    return {'MESSAGE_ID': event, 'USER_UNIT' if user else 'UNIT': name,
            '_PID': '500' if user else '1', '_COMM': 'systemd',
            '__MONOTONIC_TIMESTAMP': str(t * 1000), 'MESSAGE': 'private text'}


gdm = unit('gdm.service', 21000)
shell = unit('org.gnome.Shell@gdm.service', 23100, user=True)
pending = dict(shell, MESSAGE_ID=starting)
early = [unit('gdm.service', 16000, starting), gdm, pending]
cases = [
    (early, 24000, 'short-after-gdm'),
    (early + [dict(shell, _COMM='other')], 24100, 'short-after-gdm'),
    (early + [shell], 38000, 'greeter-unit-started'),
    (early + [unit('gnome-session-manager@gnome-login.service', 33000, user=True)],
     37000, 'greeter-unit-started'),
    (early + [unit('shutdown.target', 30000)], 32000, 'shutdown-recorded'),
    (early + [dict(gdm, MESSAGE_ID=shutdown, _COMM='systemd-logind')],
     31000, 'shutdown-recorded'),
    (early + [unit('shutdown.target', 30000, user=True)], 31000, 'short-after-gdm'),
    (early, 40000, 'inconclusive'),
    (early, 18000, 'inconclusive'),
    ([unit('liuqin-slpi.service', 20000, starting)], 22000, 'no-gdm-started-record'),
    ([dict(gdm, _PID='500')], 23000, 'no-gdm-started-record'),
    (early, 24000, 'current'),
]
ids = [f'{i + 1:032x}' for i in range(len(cases))]


def fake_journal(cmd, **kwargs):
    assert cmd[:5] == ['journalctl', '--no-pager', '-q', '-o', 'json']
    if '--list-boots' in cmd:
        return json.dumps([{'index': n - len(ids) + 1, 'boot_id': b}
                           for n, b in enumerate(ids)])
    assert '--output-fields=MESSAGE_ID,UNIT,USER_UNIT,_PID,_COMM' in cmd
    events, last, _ = cases[ids.index(cmd[cmd.index('-b') + 1])]
    if '-n' in cmd:
        return json.dumps({'__MONOTONIC_TIMESTAMP': str(last * 1000)})
    assert all('MESSAGE_ID=' + m in cmd for m in (starting, started, shutdown))
    return '\n'.join(map(json.dumps, events))


with patch.object(subprocess, 'check_output', side_effect=fake_journal):
    data = tool['report'](len(ids), ids[-1])
assert data['short_after_gdm'] == 3
assert [r['status'] for r in data['boots']] == [status for _, _, status in cases]
assert data['boots'][0]['stages_ms'] == {'gdm_starting': 16000, 'gdm_started': 21000,
                                         'shell_starting': 23100}
assert data['boots'][9]['stages_ms'] == {'slpi_starting': 20000}
output = json.dumps(data)
assert all(secret not in output for secret in ids + ['private text', 'systemd-logind'])
print(f'{len(cases)} GDM journal windows passed')
