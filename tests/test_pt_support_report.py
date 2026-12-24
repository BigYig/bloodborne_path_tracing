"""Exercise report excerpts and privacy using fabricated sessions with distinct build IDs."""
import json
import os
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

from paths import ROOT

sys.path.insert(0, str(ROOT / 'launcher'))
import bbport_help


SESSION = '\n'.join([
    'PT time: 2026-12-24 13:00:00',
    'PT build: ABCDEFGH',
    'PT session: game version 01.09',
    'GPU: Test GPU, 8192 MiB VRAM, driver 1.2.3.4 (test), Vulkan 1.3.0',
    'PT settings: enabled=1 quality=High denoiser=RR',
    *(['Filler frame'] * 600),
    'PT state: active=DLSS Ray Reconstruction',
    'PT state: active=Built-in reason=Unsupported BB_ACCESS_TOKEN="private test fixture"',
    'PT state: active=DLSS Ray Reconstruction',
    'Memory: VRAM 7900 MiB',
    'RT hitch: frame 700 started 450 ms after the last',
    *(['Filler frame'] * 12010),
    "GPU: device lost (npid='PrivatePlayer', peer 192.168.1.51)",
    'Quit after latest diagnostic',
])


class PtSupportReportTests(unittest.TestCase):
    def check_session(self, log, summary):
        self.assertIn('PT build: ABCDEFGH', log)
        self.assertIn('log lines omitted', log)
        self.assertIn('Quit after latest diagnostic', log)
        self.assertNotIn('active=Built-in', log)
        self.assertEqual(summary.count('active=DLSS Ray Reconstruction'), 2)
        self.assertGreater(summary.rfind('active=DLSS Ray Reconstruction'), summary.index('active=Built-in'))
        for expected in ('last_run.1.log', 'Log last written (UTC)', 'game version 01.09', 'driver 1.2.3.4',
                         'PT build: ABCDEFGH', 'denoiser=RR', 'active=Built-in', 'Peak sampled VRAM: 7900 MiB',
                         'RT hitch:', 'GPU: device lost', 'current installation'):
            self.assertIn(expected, summary)
        for secret in ('private test fixture', 'PrivatePlayer', '192.168.1.51'):
            self.assertNotIn(secret, log + summary)
        self.assertLess(len(summary.splitlines()), 20)

    def test_fallback_summary_and_excerpt(self):
        with tempfile.TemporaryDirectory() as folder:
            log = Path(folder) / 'last_run.1.log'
            log.write_text(SESSION, encoding='utf-8')
            content, summary = bbport_help.report_session(log)
            self.check_session(*(bbport_help.hide_report_private(text, {}) for text in (content, summary)))

    @unittest.skipUnless(sys.platform == 'win32', 'the packaged report tool runs in Windows PowerShell')
    def test_windows_zip_contains_only_the_explicit_session_log(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            user = root / 'user'
            user.mkdir()
            (root / 'Bloodborne.exe').touch()
            (user / 'last_run.log').write_text('PT build: CURRENT', encoding='utf-8')
            (user / 'last_run.1.log').write_text(SESSION, encoding='utf-8')
            (user / 'last_run.2.log').write_text('PT build: OLDEST', encoding='utf-8')
            (root / 'settings.json').write_text(json.dumps({'extra_env': 'BB_ACCESS_TOKEN="private test fixture"'}),
                                               encoding='utf-8')
            (root / 'events.json').write_text('[]', encoding='utf-8')
            (user / 'game_files_check.txt').write_text("Result for npid='PrivatePlayer'", encoding='utf-8')
            env = {**os.environ, 'BBTOOL': str(ROOT / 'packaging/windows/BB-Report-Tool.bat'),
                   'BBTOOL_PORT': str(root), 'BBTOOL_SETTINGS': str(root / 'settings.json'),
                   'BBTOOL_EVENTS': str(root / 'events.json'), 'BBTOOL_VERSION': '1.9.9',
                   'TEMP': str(root), 'TMP': str(root)}
            for name in ('last_run.1.log', 'last_run.log'):
                out = root / name.replace('.', '_')
                out.mkdir()
                env.update(BBTOOL_OUT=str(out), BBTOOL_LOG=str(user / name))
                subprocess.run(['powershell', '-NoProfile', '-ExecutionPolicy', 'Bypass', '-Command',
                                'Invoke-Expression ([IO.File]::ReadAllText($env:BBTOOL))'], env=env,
                               stdin=subprocess.DEVNULL, capture_output=True, timeout=120, check=True)
                archive, = out.glob('BB-Report-*.zip')
                with zipfile.ZipFile(archive) as zipped:
                    self.assertEqual([item for item in zipped.namelist() if item.endswith('.log')], [name])
                    log = zipped.read(name).decode('utf-8-sig')
                    summary = zipped.read('pt-summary.txt').decode('utf-8-sig')
                    if name == 'last_run.1.log':
                        self.check_session(log, summary)
                    else:
                        self.assertIn('CURRENT', summary)
                        self.assertNotIn('ABCDEFGH', summary)
                    for file in ('game_files_check.txt', 'launcher-settings.json'):
                        clean = zipped.read(file).decode('utf-8-sig')
                        self.assertNotIn('private test fixture', clean)
                        self.assertNotIn('PrivatePlayer', clean)
