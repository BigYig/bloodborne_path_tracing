"""PT launcher state is independent of upstream release and beta installations."""
from pathlib import Path
import os
import sys
import unittest

from paths import ROOT

sys.path.insert(0, str(ROOT / 'launcher'))
import bbport_launcher_win as launcher


class ReleaseIsolationTests(unittest.TestCase):
    def test_pt_config_and_window_event_use_their_own_names(self):
        appdata = Path(os.environ.get('APPDATA', Path.home()))
        self.assertEqual(launcher.CONFIG_FILE, appdata / 'bbport-pt-launcher' / 'settings.json')
        self.assertEqual(launcher.ONE_LAUNCHER, r'Local\bbport-pt-launcher')
        self.assertEqual(launcher.TO_FRONT, r'Local\bbport-pt-launcher-front')

    def test_pt_launcher_does_not_expose_a_release_or_beta_channel(self):
        for name in ('latest_release', 'newer_beta', 'update_to_offer', 'installable_releases'):
            with self.subTest(name=name):
                self.assertFalse(hasattr(launcher, name))
        self.assertNotIn('check_updates', launcher.APP_DEFAULTS)


if __name__ == '__main__':
    unittest.main()
