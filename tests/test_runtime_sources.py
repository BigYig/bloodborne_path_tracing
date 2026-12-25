# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise reproducible runtime source bundles with small, local inputs."""

from copy import copy
import csv
from hashlib import sha256
import os
from pathlib import Path
import stat
import sys
from tempfile import TemporaryDirectory
import unittest
import warnings
from zipfile import ZIP_STORED, ZipFile

from paths import ROOT

sys.path.insert(0, str(ROOT / "packaging/windows"))
import runtime_sources as sources
from stage_release_notices import COLUMNS


class RuntimeSources(unittest.TestCase):
    def setUp(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.cache = self.root / "cache"
        self.cache.mkdir()
        self.manifest = self.root / "inventory.csv"
        self.third_party = self.root / "THIRD_PARTY.md"
        self.third_party.write_bytes(b"# Runtime source documentation\n")
        self.output = self.root / "sources.zip"
        self.name = "mingw-w64-libc++-1.0-1.src.tar.zst"
        self.source = self.cache / self.name
        self.signature = self.cache / (self.name + ".sig")
        self.source.write_bytes(b"test MSYS2 archive")
        self.signature.write_bytes(b"test detached signature")
        self.row = {
            "file": "bin/libc++.dll",
            "sha256": "1" * 64,
            "package": "libc++",
            "version": "1.0-1",
            "license": "Apache-2.0 WITH LLVM-exception",
            "source_url": "https://example.com/mingw-w64-libc%2B%2B-1.0-1.src.tar.zst",
            "source_sha256": sha256(self.source.read_bytes()).hexdigest(),
            "archive_member": "msys2/" + self.name,
        }
        self.write_inventory(self.row)

    def write_inventory(self, *rows):
        with self.manifest.open("w", encoding="utf-8", newline="") as stream:
            writer = csv.DictWriter(stream, fieldnames=COLUMNS)
            writer.writeheader()
            writer.writerows(rows)

    def create(self, output=None):
        return sources.create_zip(self.cache, output or self.output, self.manifest, self.third_party)

    def verify(self):
        return sources.check_zip(self.output, self.manifest, self.third_party)

    def test_reproducible_zip_with_shared_sources(self):
        self.write_inventory(self.row, dict(self.row, file="bin/libunwind.dll", package="libunwind"))
        self.assertEqual(self.create(), 4)
        with ZipFile(self.output) as bundle:
            self.assertEqual(bundle.namelist(), sorted((
                "THIRD_PARTY.md", "runtime-sources.csv", f"msys2/{self.name}", f"msys2/{self.name}.sig")))
            self.assertTrue(all(member.compress_type == ZIP_STORED for member in bundle.infolist()))
            self.assertEqual(bundle.read("runtime-sources.csv"), self.manifest.read_bytes())
            self.assertEqual(bundle.read(f"msys2/{self.name}"), self.source.read_bytes())
            self.assertEqual(bundle.read(f"msys2/{self.name}.sig"), self.signature.read_bytes())
        os.utime(self.third_party, (1_000_000_000, 1_000_000_000))
        os.utime(self.source, (1_000_000_000, 1_000_000_000))
        second = self.root / "second.zip"
        self.create(second)
        self.assertEqual(self.output.read_bytes(), second.read_bytes())
        self.assertEqual(self.verify(), 4)

    def test_creation_refuses_overwrite(self):
        self.output.write_bytes(b"preexisting file")
        with self.assertRaises(FileExistsError):
            self.create()
        self.assertEqual(self.output.read_bytes(), b"preexisting file")

    def test_missing_source_and_signature_safely_fail(self):
        for path in (self.source, self.signature):
            with self.subTest(path=path.name):
                data = path.read_bytes()
                path.unlink()
                with self.assertRaisesRegex(ValueError, "Missing or empty file"):
                    self.create()
                self.assertFalse(self.output.exists())
                self.assertFalse(list(self.root.glob(".runtime-sources-*")))
                path.write_bytes(data)
        self.signature.write_bytes(b"")
        with self.assertRaisesRegex(ValueError, "Missing or empty file"):
            self.create()
        self.assertFalse(self.output.exists())

    def test_cache_hash_mismatch_safely_fails(self):
        self.source.write_bytes(b"tampered")
        with self.assertRaisesRegex(ValueError, "SHA-256 mismatch: msys2/"):
            self.create()
        self.assertFalse(self.output.exists())
        self.assertFalse(list(self.root.glob(".runtime-sources-*")))

    def test_conflicting_source_metadata_and_unsafe_member_path(self):
        second = dict(self.row, file="bin/libunwind.dll", package="libunwind", source_sha256="2" * 64)
        self.write_inventory(self.row, second)
        with self.assertRaisesRegex(ValueError, "Conflicting source metadata"):
            self.create()
        for path in ("", f"msys2/../{self.name}", f"/msys2/{self.name}", f"other/{self.name}"):
            with self.subTest(path=path):
                self.write_inventory(dict(self.row, archive_member=path))
                with self.assertRaisesRegex(ValueError, "archive member"):
                    self.create()
        self.write_inventory(dict(self.row, source_url="https://example.com/another.src.tar.zst"))
        with self.assertRaisesRegex(ValueError, "Source URL filename does not match"):
            self.create()

    def test_checker_rejects_changed_source_and_duplicate_entry(self):
        self.create()
        with ZipFile(self.output) as bundle:
            contents = [(copy(entry), bundle.read(entry)) for entry in bundle.infolist()]
        with ZipFile(self.output, "w") as bundle:
            for entry, data in contents:
                bundle.writestr(entry, b"changed" if entry.filename == self.row["archive_member"] else data)
        with self.assertRaisesRegex(ValueError, "SHA-256 mismatch: msys2/"):
            self.verify()
        with ZipFile(self.output, "a") as bundle, warnings.catch_warnings():
            warnings.simplefilter("ignore", UserWarning)
            bundle.writestr(self.row["archive_member"], b"duplicate")
        with self.assertRaisesRegex(ValueError, "missing, unexpected or duplicate"):
            self.verify()

    def test_checker_rejects_missing_signature(self):
        self.create()
        with ZipFile(self.output) as bundle:
            contents = [(copy(entry), bundle.read(entry)) for entry in bundle.infolist()
                        if not entry.filename.endswith(".sig")]
        with ZipFile(self.output, "w") as bundle:
            for entry, data in contents:
                bundle.writestr(entry, data)
        with self.assertRaisesRegex(ValueError, "missing, unexpected or duplicate"):
            self.verify()

    def test_checker_rejects_link_metadata_in_archive(self):
        self.create()
        with ZipFile(self.output) as bundle:
            contents = [(copy(entry), bundle.read(entry)) for entry in bundle.infolist()]
        with ZipFile(self.output, "w") as bundle:
            for entry, data in contents:
                if entry.filename == self.row["archive_member"]:
                    entry.external_attr = (stat.S_IFLNK | 0o777) << 16
                bundle.writestr(entry, data)
        with self.assertRaisesRegex(ValueError, "must be a nonempty stored file"):
            self.verify()

    def test_cache_directory_cannot_replace_a_file(self):
        self.signature.unlink()
        self.signature.mkdir()
        with self.assertRaisesRegex(ValueError, "Missing or empty file"):
            self.create()
        self.assertFalse(self.output.exists())

    def test_cache_symlink_rejected(self):
        self.signature.unlink()
        private = self.root / "outside.sig"
        private.write_bytes(b"outside cache")
        try:
            self.signature.symlink_to(private)
        except OSError as exc:
            self.skipTest(str(exc))
        with self.assertRaisesRegex(ValueError, "Linked or redirected package path"):
            self.create()
        self.assertFalse(self.output.exists())
