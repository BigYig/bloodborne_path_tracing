"""The frozen PT launcher has no runtime dependency on the updater or release feeds."""
import ast
import unittest

from paths import ROOT


class FrozenDependencyTests(unittest.TestCase):
    def test_launcher_does_not_import_upstream_updater_or_news(self):
        for filename in ('bbport_launcher_win.py', 'bbport_help.py', 'bbport_setup.py'):
            with self.subTest(filename=filename):
                text = (ROOT / 'launcher' / filename).read_text(encoding='utf-8')
                tree = ast.parse(text)
                names = set()
                for node in ast.walk(tree):
                    if isinstance(node, ast.Import):
                        names.update(alias.name for alias in node.names)
                    elif isinstance(node, ast.ImportFrom):
                        names.add(node.module)
                self.assertTrue({'bbport_update', 'bbport_news'}.isdisjoint(names))

    def test_launcher_has_no_upstream_package_urls(self):
        text = (ROOT / 'launcher' / 'bbport_launcher_win.py').read_text(encoding='utf-8')
        self.assertNotIn('api.github.com/repos/Supermedo/bloodborne_pc/releases', text)
        self.assertNotIn('api.github.com/repos/emurphy04/bloodborne_pc/releases', text)


if __name__ == '__main__':
    unittest.main()
