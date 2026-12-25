"""Upstream release notes remain readable as data and stay outside the PT UI."""
from paths import ROOT
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(ROOT / 'launcher'))
import bbport_launcher_win as L  # noqa: E402  (one copy: a second would bind the shared modules to itself)
import bbport_news  # noqa: E402


class NewsTests(unittest.TestCase):
    def test_base_port_version_has_notes(self):
        notice, sections = bbport_news.notes(L.BASE_PORT_VERSION)
        self.assertTrue(sections and all(title and items for title, items in sections))
        with patch.object(bbport_news, 'L', L):
            self.assertTrue(notice is None or notice())

    def test_pt_launcher_has_no_upstream_news_surface(self):
        self.assertEqual(L.VERSION, '1.0.0')
        self.assertEqual(L.VERSION_TEXT, '1.0.0 PT')
        self.assertFalse(hasattr(L.Launcher, 'maybe_show_news'))
        self.assertFalse(hasattr(L.Launcher, 'open_news'))


if __name__ == '__main__':
    unittest.main()
