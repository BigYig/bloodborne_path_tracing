import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

PORT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(PORT / 'scripts'))
from game_dir import checked_game_dir, owned_overlay


class GameDirectoryTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.port = self.root / 'Port Folder'
        self.port.mkdir()
        self.data = self.root / 'Data Folder'
        self.setting = self.data / 'out' / 'game-dir.txt'
        self.setting.parent.mkdir(parents=True)

    def game(self, path):
        path.mkdir(parents=True)
        (path / 'eboot.bin').touch()
        return path

    def test_explicit_path_overrides_configured_and_sibling_paths(self):
        self.game(self.root / 'CUSA03173')
        self.game(self.data / 'Configured Game')
        explicit = self.game(self.port / 'Explicit Game')
        self.setting.write_text('Configured Game\n', encoding='utf-8')
        self.assertEqual(checked_game_dir(self.port, self.data, {'BB_GAME_DIR': 'Explicit Game'}), explicit)
        with self.assertRaisesRegex(ValueError, 'Missing Game'):
            checked_game_dir(self.port, self.data, {'BB_GAME_DIR': 'Missing Game'})

    def test_shell_resolver_reads_relative_utf8_path_from_data(self):
        configured = self.game(self.data / 'Répertoire du jeu')
        self.setting.write_bytes('Répertoire du jeu\r\n'.encode('utf-8-sig'))
        env = dict(os.environ, PYTHONUTF8='1')
        env.pop('BB_GAME_DIR', None)
        result = subprocess.run(
            [sys.executable, PORT / 'scripts' / 'game_dir.py', 'resolve', self.data],
            cwd=self.port, env=env, check=True, capture_output=True, text=True, encoding='utf-8',
        )
        self.assertEqual(Path(result.stdout.rstrip('\r\n')), configured)

    def test_sibling_default_and_missing_game_guidance(self):
        with self.assertRaisesRegex(ValueError, 'BB_GAME_DIR.*game-dir.txt'):
            checked_game_dir(self.port, self.data, {})
        sibling = self.game(self.root / 'CUSA03173')
        self.assertEqual(checked_game_dir(self.port, self.data, {}), sibling)

    def test_cleanup_leaves_a_game_with_the_overlay_prefix_intact(self):
        original = self.game(self.root / 'mod-game-original')
        overlay = self.game(self.setting.parent / 'mod-game-test')
        self.assertFalse(owned_overlay(original, original))
        self.assertFalse(owned_overlay(original / 'mod-game-child', original))
        self.assertFalse(owned_overlay(original, original / 'Game'))
        self.assertTrue(owned_overlay(overlay, original))
        for view in (original, overlay):
            subprocess.run(
                [sys.executable, PORT / 'scripts' / 'game_dir.py', 'cleanup', view, original], check=True,
            )
        self.assertTrue((original / 'eboot.bin').is_file())
        self.assertFalse(overlay.exists())

    def test_runners_have_no_developer_game_path(self):
        for runner in ('run.py', 'run.sh'):
            contents = (PORT / runner).read_text(encoding='utf-8')
            self.assertNotIn('shadps4-win64', contents)
            self.assertNotRegex(contents, r'(?i)[a-z]:[\\/]+(?:mods|users)[\\/]+')


if __name__ == '__main__':
    unittest.main()
