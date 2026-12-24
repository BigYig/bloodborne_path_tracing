# SPDX-License-Identifier: GPL-2.0-or-later
"""Stage the attribution and required dependency notices for the Windows ZIP."""

import argparse
from pathlib import Path


MSYS2_PACKAGES = ("protobuf", "abseil-cpp", "openssl", "miniupnpc", "zlib")
VENDORED_PACKAGES = ("sirit", "imgui")


def stage_notices(repo: Path, dest: Path, msys2_root: Path) -> None:
    msys2_licenses = msys2_root / "clang64" / "share" / "licenses"
    sources = {name: msys2_licenses / name / "LICENSE" for name in MSYS2_PACKAGES}
    sources.update(
        (name, repo / "gpu" / "third_party" / name / "LICENSE.txt")
        for name in VENDORED_PACKAGES
    )
    notices = {}
    for name, source in sources.items():
        try:
            notice = source.read_bytes()
        except OSError as exc:
            raise ValueError(f"Cannot read required {name} license at {source}: {exc}") from exc
        if not notice.strip():
            raise ValueError(f"Required {name} license is empty at {source}")
        notices[name] = notice

    # Keep one player guide and one set of credits. Only the source checkout has build tools.
    readme = (repo / "README.md").read_text(encoding="utf-8")
    intro, _, rest = readme.partition("\n## Building from source\n")
    _, heading, credits = rest.partition("\n## Credits\n")
    if not heading or "\n## License\n" not in credits:
        raise ValueError("README.md needs build, credits and license sections in that order")
    packaged = intro + heading + credits
    upstream = "https://github.com/Supermedo/bloodborne_pc/blob/windows-v1.9.9/"
    links = {
        "packaging/windows/README-Windows.txt": "README-Windows.txt",
        "docs/INPUT.md": upstream + "docs/INPUT.md",
        "docs/original-readme/README.md": upstream + "docs/original-readme/README.md",
        "gpu/bbnet/SHADNET-PORT.md": "licenses/online-code-NOTICE.md",
        "gpu/dlss_bridge/LICENSE.txt": "licenses/bbport_dlss-LICENSE.txt",
    }
    for source, target in links.items():
        packaged = packaged.replace(f"]({source})", f"]({target})")

    # Preserve the notice bytes and derive the credits from the source README.
    license_dir = dest / "licenses"
    license_dir.mkdir(parents=True, exist_ok=True)
    for name, notice in notices.items():
        (license_dir / f"{name}-LICENSE.txt").write_bytes(notice)
    (dest / "README.md").write_text(packaged, encoding="utf-8", newline="\n")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dest", type=Path)
    parser.add_argument("msys2_root", type=Path)
    args = parser.parse_args()
    try:
        stage_notices(Path(__file__).resolve().parents[2], args.dest, args.msys2_root)
    except (OSError, ValueError) as exc:
        parser.exit(1, f"Could not stage Windows package notices: {exc}\n")


if __name__ == "__main__":
    main()
