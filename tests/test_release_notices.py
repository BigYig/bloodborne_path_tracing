# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the release runtime inventory against a small staged Windows package."""

import csv
from hashlib import sha256
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import unittest

from paths import ROOT

sys.path.insert(0, str(ROOT / "packaging/windows"))
import stage_release_notices as release


class ReleaseNotices(unittest.TestCase):
    def setUp(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        self.root = self.work / "stage"
        self.prefix = self.work / "msys2"
        self.repo = self.work / "checkout"
        self.inventory = self.repo / "packaging/windows/runtime-sources.csv"
        self.binary = self.root / "bin/SDL3.dll"
        self.binary.parent.mkdir(parents=True)
        self.binary.write_bytes(b"fixture DLL")
        self.add_file(self.prefix / "clang64/bin/SDL3.dll")
        self.row = {
            "file": "bin/SDL3.dll",
            "sha256": sha256(self.binary.read_bytes()).hexdigest(),
            "package": "sdl3",
            "version": "3.4.16-1",
            "license": "Zlib",
            "source_url": "https://example.com/sdl3.src.tar.zst",
            "source_sha256": "1" * 64,
            "archive_member": "",
        }
        self.write_inventory(self.row)

    def write_inventory(self, *rows):
        self.inventory.parent.mkdir(parents=True, exist_ok=True)
        with self.inventory.open("w", newline="", encoding="utf-8") as stream:
            writer = csv.DictWriter(stream, fieldnames=release.COLUMNS)
            writer.writeheader()
            writer.writerows(rows)

    def add_file(self, path):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b"fixture notice")

    def verify(self):
        release.check_runtime(self.root, release.load_inventory(self.inventory),
                              self.prefix / "clang64/bin")

    def test_runtime_hash_mismatch(self):
        self.verify()
        self.binary.write_bytes(b"different contents")
        with self.assertRaisesRegex(ValueError, "hash mismatch: bin/SDL3.dll"):
            self.verify()

    def test_missing_and_new_runtime_dlls(self):
        self.binary.unlink()
        with self.assertRaisesRegex(ValueError, "Missing MSYS2 DLLs: bin/sdl3.dll"):
            self.verify()
        self.binary.write_bytes(b"fixture DLL")
        self.add_file(self.prefix / "clang64/bin/libnew.dll")
        self.add_file(self.binary.parent / "LIBNEW.DLL")
        with self.assertRaisesRegex(ValueError, "Unlisted MSYS2 DLLs: bin/libnew.dll"):
            self.verify()

    def test_vendor_dlls_use_their_own_notices(self):
        for name in ("D3D12Core.dll", "amd_fidelityfx_loader_dx12.dll", "nvngx_dlss.dll"):
            self.add_file(self.binary.parent / name)
        self.verify()

    def test_invalid_inventory_paths_and_duplicates(self):
        for field, value in (
            ("file", "bin/../other.dll"),
            ("file", "bin/C:\\other.dll"),
            ("file", "C:/bin/other.dll"),
            ("package", "../sdl3"),
            ("source_url", "file:///local/private"),
            ("source_url", "https://secret@example.com/source"),
            ("archive_member", "/msys2/source.tar.zst"),
            ("archive_member", "msys2/../source.tar.zst"),
        ):
            with self.subTest(field=field, value=value):
                self.write_inventory(dict(self.row, **{field: value}))
                with self.assertRaises(ValueError):
                    self.verify()
        self.write_inventory(self.row, dict(self.row, file="bin/sdl3.dll"))
        with self.assertRaisesRegex(ValueError, "Duplicate DLL path"):
            self.verify()

    def test_stage_recursive_notices_and_explicit_fallback(self):
        licenses = self.prefix / "clang64/share/licenses"
        for package in release.STATIC_PACKAGES:
            if package != "boost":
                self.add_file(licenses / release.NOTICE_DIRS.get(package, package) / "LICENSE")
        self.add_file(licenses / "SDL3/subdir/COPYING")
        for filename in release.VENDORED_NOTICES.values():
            self.add_file(self.repo / filename)
        for filename in release.TERMS:
            self.add_file(self.repo / filename)
        additional = self.repo / "packaging/windows/additional-notices"
        self.add_file(additional / "Python/LICENSE")
        with self.assertRaisesRegex(ValueError, "Missing notice directory: boost"):
            release.stage(self.repo, self.root, self.prefix)
        self.add_file(additional / "msys2/boost/LICENSE")
        release.stage(self.repo, self.root, self.prefix)
        release.check(self.root, self.prefix)
        for filename in ("licenses/msys2/sdl3/subdir/COPYING",
                         "licenses/additional/msys2/boost/LICENSE",
                         "licenses/additional/Python/LICENSE",
                         "licenses/vendored/LibAtrac9-LICENSE.txt",
                         *release.TERMS):
            self.assertTrue((self.root / filename).is_file(), filename)
        self.assertEqual((self.root / release.INVENTORY).read_bytes(), self.inventory.read_bytes())

    def test_notice_copy_rejects_symlinks(self):
        source = self.work / "notices"
        source.mkdir()
        sibling = self.work / "outside"
        self.add_file(sibling / "PRIVATE.txt")
        try:
            (source / "linked").symlink_to(sibling, target_is_directory=True)
        except OSError as exc:
            self.skipTest(str(exc))
        with self.assertRaisesRegex(ValueError, "Linked or redirected package path"):
            release.copy_notices(source, self.root / "licenses")
        self.assertFalse((self.root / "licenses").exists())
