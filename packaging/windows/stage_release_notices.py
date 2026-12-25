# SPDX-License-Identifier: GPL-2.0-or-later
"""Stage the release's component terms, runtime inventory and dependency notices."""

import argparse
import csv
import hashlib
from pathlib import Path
import re
import shutil
from urllib.parse import urlsplit


INVENTORY = Path("licenses/runtime-sources.csv")
TERMS = ("COMPONENT_TERMS.md", "THIRD_PARTY.md")
COLUMNS = ("file", "sha256", "package", "version", "license", "source_url",
           "source_sha256", "archive_member")
STATIC_PACKAGES = ("miniupnpc", "boost", "fmt", "robin-map", "vulkan-headers",
                   "vulkan-memory-allocator", "spirv-headers", "spirv-tools",
                   "nlohmann-json", "zycore-c")
NOTICE_DIRS = {
    "nlohmann-json": "json",
    "openjpeg2": "openjpeg",
    "sdl3": "SDL3",
    "vulkan-memory-allocator": "VulkanMemoryAllocator",
}
VENDORED_NOTICES = {
    "DejaVu-LICENSE.txt": "gpu/third_party/fonts/LICENSE-DejaVu.txt",
    "FSR-Vulkan-LICENSE.txt": "gpu/third_party/fsr-vulkan/LICENSE.txt",
    "FSR-Vulkan-NOTICE.md": "gpu/third_party/fsr-vulkan/NOTICE.md",
    "FidelityFX-1.1.4-LICENSE.txt": "gpu/third_party/fsr-vulkan/upstream/ffx-1.1.4/sdk/LICENSE.txt",
    "LibAtrac9-LICENSE.txt": "third_party/LibAtrac9/LICENSE",
    "SPIRV-Headers-LICENSE.txt": "gpu/third_party/sirit/externals/SPIRV-Headers/LICENSE",
    "half-LICENSE.txt": "gpu/third_party/half/LICENSE.txt",
    "magic_enum-LICENSE.txt": "gpu/third_party/magic_enum/LICENSE",
    "miniz-LICENSE.txt": "gpu/third_party/miniz/LICENSE",
    "shadPS4-LICENSE.txt": "gpu/shadps4/LICENSE",
    "xbyak-COPYRIGHT.txt": "gpu/third_party/xbyak/COPYRIGHT",
}
DLL_NAME = re.compile(r"[a-z0-9_+-][a-z0-9_.+-]*\.dll", re.IGNORECASE | re.ASCII)
SHA256 = re.compile(r"[a-fA-F0-9]{64}")
PACKAGE = re.compile(r"[a-z0-9][a-z0-9_.+-]*")
MEMBER_PART = re.compile(r"[A-Za-z0-9_.+-]+")


def require_plain(path: Path) -> None:
    if path.resolve() != path.absolute():
        raise ValueError(f"Linked or redirected package path: {path.name}")


def require_file(path: Path) -> None:
    require_plain(path)
    if not path.is_file() or not path.stat().st_size:
        raise ValueError(f"Missing or empty file: {path.name}")


def load_inventory(path: Path) -> dict:
    require_file(path)
    with path.open(encoding="utf-8", newline="") as stream:
        rows = csv.DictReader(stream, strict=True)
        if tuple(rows.fieldnames or ()) != COLUMNS:
            raise ValueError("Invalid runtime-sources.csv header")
        inventory = {}
        for row in rows:
            where = f"runtime-sources.csv line {rows.line_num}"
            if None in row or any(value is None or (value and not value.isprintable())
                                  for value in row.values()):
                raise ValueError(f"Invalid columns in {where}")
            filename = row["file"]
            if not filename.startswith("bin/") or not DLL_NAME.fullmatch(filename[4:]):
                raise ValueError(f"Invalid DLL path in {where}")
            key = filename.casefold()
            if key in inventory:
                raise ValueError(f"Duplicate DLL path in {where}")
            if not SHA256.fullmatch(row["sha256"]) or not PACKAGE.fullmatch(row["package"]):
                raise ValueError(f"Invalid DLL hash or package in {where}")
            if not row["version"].strip() or not row["license"].strip():
                raise ValueError(f"Missing version or license in {where}")
            url = urlsplit(row["source_url"])
            if (url.scheme != "https" or not url.hostname or url.username is not None
                    or any(char.isspace() for char in row["source_url"]) or "\\" in row["source_url"]):
                raise ValueError(f"Invalid source URL in {where}")
            member = row["archive_member"]
            if member and any(not MEMBER_PART.fullmatch(part) or part in {".", ".."}
                              for part in member.split("/")):
                raise ValueError(f"Invalid archive member in {where}")
            source_hash = row["source_sha256"]
            if not SHA256.fullmatch(source_hash):
                raise ValueError(f"Invalid source hash in {where}")
            inventory[key] = row
    if not inventory:
        raise ValueError("runtime-sources.csv has no DLLs")
    return inventory


def check_runtime(root: Path, inventory: dict, msys2_bin: Path | None = None) -> None:
    binary = root / "bin"
    require_plain(binary)
    staged = {}
    for path in binary.iterdir():
        if DLL_NAME.fullmatch(path.name):
            key = f"bin/{path.name.casefold()}"
            if key in staged:
                raise ValueError(f"Duplicate staged DLL: {path.name}")
            staged[key] = path

    # Classify only DLLs available from this CLANG64 prefix. Other providers have their own notices.
    if msys2_bin is not None:
        require_plain(msys2_bin)
        prefix_dlls = {f"bin/{path.name.casefold()}" for path in msys2_bin.iterdir()
                       if path.is_file() and DLL_NAME.fullmatch(path.name)}
        unexpected = (staged.keys() & prefix_dlls) - inventory.keys()
        if unexpected:
            raise ValueError(f"Unlisted MSYS2 DLLs: {', '.join(sorted(unexpected))}")

    missing = inventory.keys() - staged.keys()
    if missing:
        raise ValueError(f"Missing MSYS2 DLLs: {', '.join(sorted(missing))}")
    for key, row in inventory.items():
        path = staged[key]
        require_file(path)
        with path.open("rb") as stream:
            actual = hashlib.file_digest(stream, "sha256").hexdigest()
        if actual != row["sha256"].lower():
            raise ValueError(f"MSYS2 DLL hash mismatch: {row['file']}")


def notice_files(folder: Path):
    require_plain(folder)
    if not folder.is_dir():
        raise ValueError(f"Missing notice directory: {folder.name}")
    files = []
    for path in sorted(folder.rglob("*")):
        require_plain(path)
        if not path.is_dir():
            require_file(path)
            files.append(path)
    if not files:
        raise ValueError(f"No files in notice directory: {folder.name}")
    return files


def copy_file(source: Path, target: Path) -> None:
    require_file(source)
    require_plain(target)
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, target)


def copy_notices(source: Path, target: Path) -> None:
    for path in notice_files(source):
        copy_file(path, target / path.relative_to(source))


def runtime_packages(inventory: dict) -> set:
    return {row["package"] for row in inventory.values()} | set(STATIC_PACKAGES)


def stage(repo: Path, root: Path, msys2_root: Path) -> None:
    source = repo / "packaging/windows/runtime-sources.csv"
    inventory = load_inventory(source)
    clang = msys2_root / "clang64"
    check_runtime(root, inventory, clang / "bin")
    additional = repo / "packaging/windows/additional-notices"
    for package in sorted(runtime_packages(inventory)):
        notices = clang / "share/licenses" / NOTICE_DIRS.get(package, package)
        if notices.exists():
            copy_notices(notices, root / "licenses/msys2" / package)
        else:
            # A source-supplied notice fills the gap when a package installs no license tree.
            notice_files(additional / "msys2" / package)
    for name, filename in VENDORED_NOTICES.items():
        copy_file(repo / filename, root / "licenses/vendored" / name)
    copy_notices(additional, root / "licenses/additional")
    copy_file(source, root / INVENTORY)
    for name in TERMS:
        copy_file(repo / name, root / name)


def check(root: Path, msys2_root: Path | None = None) -> None:
    inventory = load_inventory(root / INVENTORY)
    check_runtime(root, inventory, msys2_root / "clang64/bin" if msys2_root else None)
    for name in TERMS:
        require_file(root / name)
    for name in VENDORED_NOTICES:
        require_file(root / "licenses/vendored" / name)
    notice_files(root / "licenses/additional")
    for package in sorted(runtime_packages(inventory)):
        notices = root / "licenses/msys2" / package
        if not notices.exists():
            notices = root / "licenses/additional/msys2" / package
        notice_files(notices)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dest", type=Path)
    parser.add_argument("msys2_root", type=Path)
    args = parser.parse_args()
    try:
        stage(Path(__file__).resolve().parents[2], args.dest.absolute(), args.msys2_root.absolute())
    except (OSError, ValueError, csv.Error) as exc:
        parser.exit(1, f"Could not stage release notices: {exc}\n")


if __name__ == "__main__":
    main()
