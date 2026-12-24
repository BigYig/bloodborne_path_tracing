"""The Windows launcher keeps a bounded support log across launches."""
from pathlib import Path
import os
import tempfile
import unittest
from unittest import mock

from test_launcher_background import L


class RunLogTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.path = Path(directory.name) / 'last_run.log'
        self.notes = []

    def test_preserves_two_sessions_and_restarts_stay_in_current_log(self):
        for number in range(4):
            log = L.RunLog(self.path, self.notes.append)
            log.write(f'Runtime: first start {number}\n')
            log.write(f'Runtime: restart {number}\n')
            log.close()
        for number, path in enumerate((self.path, self.path.with_suffix('.1.log'), self.path.with_suffix('.2.log'))):
            self.assertEqual(path.read_text(encoding='utf-8').splitlines()[1:],
                             [f'Runtime: first start {3 - number}', f'Runtime: restart {3 - number}'])
        self.assertEqual(self.notes, [])

    def test_rewrites_in_batches_preserving_startup_and_complete_utf8_tail(self):
        with mock.patch.multiple(L.RunLog, MAX_BYTES=2048, STARTUP_BYTES=140):
            log = L.RunLog(self.path, self.notes.append)
            startup = 'PT: startup settings'
            log.write(startup + '\n')
            lines = [f'Runtime: {number:04d} Hunter’s Dream 夜 ' * 3 for number in range(200)]
            with mock.patch.object(log, 'compact', wraps=log.compact) as compact:
                for line in lines:
                    log.write(line + '\r\n')
                    self.assertLessEqual(self.path.stat().st_size, log.MAX_BYTES)
                self.assertLess(compact.call_count, len(lines) // 2)
            log.close()
        _, kept_startup, omitted, *tail = self.path.read_text(encoding='utf-8').splitlines()
        self.assertEqual(kept_startup, startup)
        self.assertEqual(omitted + '\n', L.RunLog.OMITTED.decode())
        self.assertGreater(len(tail), 1)
        self.assertEqual(tail, lines[-len(tail):])
        self.assertEqual(self.notes, [])

    def test_failed_rotation_keeps_original_session(self):
        self.path.write_bytes(b'previous session\n')
        with mock.patch.object(Path, 'replace', side_effect=PermissionError('locked')):
            log = L.RunLog(self.path, self.notes.append)
        log.write('new session\n')
        log.close()
        self.assertEqual(self.path.read_bytes(), b'previous session\n')
        self.assertEqual(len(self.notes), 1)

    def test_failed_compaction_keeps_current_session(self):
        with mock.patch.multiple(L.RunLog, MAX_BYTES=512, STARTUP_BYTES=80):
            log = L.RunLog(self.path, self.notes.append)
            for _ in range(7):
                log.write('a' * 64 + '\n')
            original = self.path.read_bytes()
            with mock.patch.object(Path, 'replace', side_effect=PermissionError('locked')):
                log.write('b' * 64 + '\n')
            log.close()
        self.assertEqual(self.path.read_bytes(), original)
        self.assertEqual(list(self.path.parent.iterdir()), [self.path])
        self.assertEqual(len(self.notes), 1)

    def test_detailed_probe_environment_does_not_enable_validation(self):
        settings = dict(L.APP_DEFAULTS)
        with mock.patch.dict(os.environ, {}, clear=True):
            default = L.game_environment(settings, {})
            detailed = L.game_environment(settings, {}, pt_diagnostics=True)
        self.assertEqual({key: value for key, value in detailed.items() if key not in default},
                         {'BB_PT_DIAGNOSTICS': '1', 'BB_FRAME_STATS': '1', 'BB_GPU_PROFILE': '1'})


if __name__ == '__main__':
    unittest.main()
