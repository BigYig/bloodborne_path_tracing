# SPDX-License-Identifier: GPL-2.0-or-later
"""Create or check the runtime source ZIP from a locally verified MSYS2 cache.

Verify each detached signature separately with gpgv and a trusted MSYS2
keyring before using the cache. This tool checks source hashes and ships the
original signatures for independent verification.
"""

import argparse
import csv
import hashlib
import os
from pathlib import Path
import re
import stat
from tempfile import TemporaryDirectory
from urllib.parse import unquote, urlsplit
from zipfile import BadZipFile, ZIP_STORED, ZipFile, ZipInfo

from stage_release_notices import load_inventory, require_file, require_plain


SOURCE_MEMBER = re.compile(r"msys2/(mingw-w64-[A-Za-z0-9_.+-]+\.src\.tar\.zst)")
BLOCK_SIZE = 1024 * 1024


def read_sources(inventory: dict) -> dict[str, str]:
    sources = {}
    members = {}
    for row in inventory.values():
        member = row["archive_member"]
        match = SOURCE_MEMBER.fullmatch(member)
        if not match:
            raise ValueError(f"Missing or invalid source archive member for {row['file']}")
        url = row["source_url"]
        if unquote(urlsplit(url).path.rsplit("/", 1)[-1]) != match[1]:
            raise ValueError(f"Source URL filename does not match {member}")
        # Different binary packages can come from the same MSYS2 source package.
        metadata = (member, url, row["source_sha256"].lower(), row["version"], row["license"])
        key = member.casefold()
        if members.setdefault(key, metadata) != metadata:
            raise ValueError(f"Conflicting source metadata for {member}")
        sources[member] = metadata[2]
    return sources


def digest_file(path: Path) -> str:
    require_file(path)
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def expected_members(manifest: Path, third_party: Path) -> dict[str, str | None]:
    entries = {
        "runtime-sources.csv": digest_file(manifest),
        "THIRD_PARTY.md": digest_file(third_party),
    }
    for member, digest in read_sources(load_inventory(manifest)).items():
        entries[member] = digest
        entries[member + ".sig"] = None
    return entries


def write_member(bundle: ZipFile, member: str, source: Path, digest: str | None) -> None:
    require_file(source)
    entry = ZipInfo(member)
    entry.create_system = 3
    entry.external_attr = (stat.S_IFREG | 0o644) << 16
    entry.compress_type = ZIP_STORED
    entry.file_size = source.stat().st_size
    actual = hashlib.sha256()
    with source.open("rb") as stream, bundle.open(entry, "w") as target:
        while block := stream.read(BLOCK_SIZE):
            target.write(block)
            actual.update(block)
    if not entry.file_size:
        raise ValueError(f"Empty ZIP member: {member}")
    if digest is not None and actual.hexdigest() != digest:
        raise ValueError(f"SHA-256 mismatch: {member}")


def create_zip(cache: Path, output: Path, manifest: Path, third_party: Path) -> int:
    require_plain(cache)
    require_plain(output)
    if output.exists():
        raise FileExistsError(f"Output already exists: {output.name}")
    entries = expected_members(manifest, third_party)
    documents = {"runtime-sources.csv": manifest, "THIRD_PARTY.md": third_party}
    # Stage the complete ZIP beside the destination and install it without replacing any file.
    with TemporaryDirectory(prefix=".runtime-sources-", dir=output.parent) as directory:
        temporary = Path(directory) / output.name
        with ZipFile(temporary, "x", compression=ZIP_STORED) as bundle:
            for member, digest in sorted(entries.items()):
                source = documents.get(member, cache / member.rsplit("/", 1)[-1])
                write_member(bundle, member, source, digest)
        if os.name == "nt":
            temporary.rename(output)
        else:
            output.hardlink_to(temporary)
    return len(entries)


def check_zip(output: Path, manifest: Path, third_party: Path) -> int:
    require_file(output)
    entries = expected_members(manifest, third_party)
    with ZipFile(output) as bundle:
        actual_names = bundle.namelist()
        if len(actual_names) != len(set(actual_names)) or set(actual_names) != entries.keys():
            raise ValueError("ZIP has missing, unexpected or duplicate members")
        for member, digest in sorted(entries.items()):
            entry = bundle.getinfo(member)
            if (entry.orig_filename != member or entry.compress_type != ZIP_STORED or entry.flag_bits & 1
                    or stat.S_IFMT(entry.external_attr >> 16) != stat.S_IFREG or not entry.file_size):
                raise ValueError(f"ZIP member must be a nonempty stored file: {member}")
            with bundle.open(entry) as stream:
                actual = hashlib.file_digest(stream, "sha256").hexdigest()
            if digest is not None and actual != digest:
                raise ValueError(f"SHA-256 mismatch: {member}")
    return len(entries)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    repo = Path(__file__).resolve().parents[2]
    parser.add_argument("--manifest", type=Path, default=repo / "packaging/windows/runtime-sources.csv")
    parser.add_argument("--third-party", type=Path, default=repo / "THIRD_PARTY.md")
    parser.add_argument("--cache", type=Path, help="directory with verified source archives and signatures")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path, help="new ZIP to create")
    mode.add_argument("--check", type=Path, metavar="ZIP", help="existing ZIP to check against the manifest")
    args = parser.parse_args()
    if args.output and args.cache is None:
        parser.error("--output requires --cache")
    try:
        if args.check:
            count = check_zip(args.check, args.manifest, args.third_party)
            print(f"Verified {count} runtime source ZIP members against the release manifest")
        else:
            count = create_zip(args.cache, args.output, args.manifest, args.third_party)
            print(f"Wrote {count} runtime source ZIP members")
    except (OSError, ValueError, EOFError, csv.Error, BadZipFile) as exc:
        parser.exit(1, f"Runtime source ZIP: {exc}\n")


if __name__ == "__main__":
    main()
