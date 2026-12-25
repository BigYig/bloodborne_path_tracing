# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the Windows package credits and license requirements without a game install."""
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory
import unittest
import uuid

from paths import ROOT

sys.path.insert(0, str(ROOT / 'packaging/windows'))
from check_pt_package import check_notices
from stage_pt_notices import MSYS2_PACKAGES, stage_notices


class PackageNotices(unittest.TestCase):
    def setUp(self):
        work = TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.prefix = Path(work.name) / 'MSYS2 with spaces'
        self.dest = Path(work.name) / 'PT package'
        for name in MSYS2_PACKAGES:
            path = self.license(name)
            path.parent.mkdir(parents=True)
            path.write_bytes(name.encode('ascii') + b' license\r\n')
        for name in ('README-Windows.txt', 'LICENSE', 'docs/INPUT.md', 'COMPONENT_TERMS.md', 'THIRD_PARTY.md',
                     'licenses/online-code-NOTICE.md', 'licenses/bbport_dlss-LICENSE.txt',
                     'licenses/GPL-3.0.txt'):
            path = self.dest / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b'test notice')
        stage_notices(ROOT, self.dest, self.prefix)

    def license(self, name):
        return self.prefix / 'clang64/share/licenses' / name / 'LICENSE'

    def test_player_guide_and_notices_without_dlss(self):
        check_notices(self.dest)
        readme = (self.dest / 'README.md').read_text(encoding='utf-8')
        self.assertTrue(readme.startswith('# Bloodborne Path Tracing for Windows'))
        self.assertIn('windows-v1.9.9', readme)
        self.assertNotIn('/releases/latest', readme)
        self.assertNotIn('## Building from source', readme)
        for target in re.findall(r'\]\(([^)]+)\)', readme):
            if not target.startswith(('https://', '#')):
                self.assertTrue((self.dest / target).is_file(), target)
        for name in ('protobuf', 'abseil-cpp', 'openssl', 'miniupnpc', 'zlib', 'sirit', 'imgui'):
            source = (ROOT / 'gpu/third_party' / name / 'LICENSE.txt'
                      if name in ('sirit', 'imgui') else self.license(name))
            self.assertEqual((self.dest / f'licenses/{name}-LICENSE.txt').read_bytes(),
                             source.read_bytes())

    def test_empty_or_missing_notice_fails(self):
        self.license('openssl').write_bytes(b' \n')
        with self.assertRaisesRegex(ValueError, 'openssl'):
            stage_notices(ROOT, self.dest, self.prefix)
        (self.dest / 'licenses/imgui-LICENSE.txt').unlink()
        with self.assertRaisesRegex(ValueError, 'imgui'):
            check_notices(self.dest)

    def test_dlss_requires_matching_project_and_license(self):
        binary = self.dest / 'bin'
        binary.mkdir()
        bridge = binary / 'bbport_dlss.dll'
        bridge.write_bytes(b'stale bridge')
        (binary / 'nvngx_dlss.dll').write_bytes(b'runtime')
        with self.assertRaisesRegex(ValueError, 'project ID'):
            check_notices(self.dest)
        source = (ROOT / 'gpu/dlss_bridge/bbport_dlss_bridge.cpp').read_text(encoding='utf-8')
        guid = re.search(r'ProjectId\[\] = "([^"]+)"', source)[1]
        self.assertEqual(uuid.UUID(guid).version, 4)
        self.assertNotEqual(guid, '42359704-c9f3-4806-9fb5-d469000fdb8a')
        bridge.write_bytes(guid.encode('ascii'))
        with self.assertRaisesRegex(ValueError, 'NVIDIA-DLSS-LICENSE'):
            check_notices(self.dest)
        (self.dest / 'licenses/NVIDIA-DLSS-LICENSE.txt').write_bytes(b'notice')
        check_notices(self.dest)
