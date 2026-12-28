# SPDX-License-Identifier: GPL-2.0-or-later
"""Reject incomplete PT packages and accidental developer builds before making the ZIP."""
import csv
from pathlib import Path
import re
import sys

from stage_pt_notices import MSYS2_PACKAGES, VENDORED_PACKAGES
from stage_release_notices import check as check_release_notices

WORLD_FILES = ('rt_areas.txt', 'rt_lamp_marks.txt', 'rt_mesh_marks.txt', 'rt_sprite_marks.txt')
REQUIRED = ('Bloodborne.exe', 'Play Bloodborne.exe', '_internal/base_library.zip',
            '_internal/python314.dll', 'bin/bb-probe.exe', 'bin/SDL3.dll', 'run.py',
            'RELEASE_NOTES.md',
            'scripts/game_dir.py', 'scripts/prepare.py', 'patches/Bloodborne.xml',
            'bin/LocalChalice/catalog.bin', 'licenses/LICENSE-BB.Chalices.Reborn.txt',
            'bin/fsr24/amd_fidelityfx_upscaler_dx12.dll', 'bin/fsr24/amd_fidelityfx_upscaler_vk.dll',
            'bin/fsr24/amd_fidelityfx_framegeneration_dx12.dll', 'licenses/AMD-FSR-SDK-2.4-LICENSE.md',
            *WORLD_FILES)
PRIVATE = ('user', 'out', 'mods', 'bbport.ini', 'input.ini', 'game-dir.txt', 'rt_items_taken.txt',
           'rt_sprite_spots.txt', 'pt_bench.py', 'fog_wisps_preview.py', 'rom_water_capture.h',
           'eboot.bin', 'dvdroot_ps4', 'SPRJ0005', 'PROJECT_NOTES.md', 'bb-probe-seamless.exe')


def check_notices(root):
    required = ['LICENSE', 'README.md', 'README-Windows.txt', 'licenses/online-code-NOTICE.md',
                'licenses/GPL-3.0.txt', 'licenses/bbport_dlss-LICENSE.txt']
    required.extend(f'licenses/{name}-LICENSE.txt' for name in MSYS2_PACKAGES + VENDORED_PACKAGES)
    bridge = root / 'bin/bbport_dlss.dll'
    if bridge.exists() or any((root / 'bin').glob('nvngx_dlss*.dll')):
        required.append('licenses/NVIDIA-DLSS-LICENSE.txt')
        if not bridge.is_file() or not (root / 'bin/nvngx_dlss.dll').is_file():
            raise ValueError('Incomplete DLSS package. Include the bridge and Super Resolution runtime.')
        # A stale bridge would give NGX the upstream application's identity.
        source = Path(__file__).resolve().parents[2] / 'gpu/dlss_bridge/bbport_dlss_bridge.cpp'
        project = re.search(rb'constexpr char ProjectId\[\] = "([0-9a-f-]{36})";', source.read_bytes())
        if not project or project[1] not in bridge.read_bytes():
            raise ValueError('Rebuild bbport_dlss.dll with the current NGX project ID')
    for name in required:
        if not (root / name).is_file() or not (root / name).read_bytes().strip():
            raise ValueError(f'Missing or empty notice {name}')
    readme = (root / 'README.md').read_text(encoding='utf-8')
    for credit in ('Supermedo', 'windows-v1.9.9', 'IFreemz', 'NVIDIA DLSS SDK', 'Ray Reconstruction',
                   'nvngx_dlssd.dll', 'trademarks of NVIDIA Corporation'):
        if credit not in readme:
            raise ValueError(f'Missing README credit {credit}')


def check(root, msys2_root=None):
    check_notices(root)
    for name in REQUIRED:
        if not (root / name).is_file() or not (root / name).stat().st_size:
            raise ValueError(f'Missing package file {name}')
    check_release_notices(root, msys2_root)
    for path in root.rglob('*'):
        if (path.name in PRIVATE or '.before-' in path.name or path.suffix in ('.bak', '.log')
                or path.relative_to(root).as_posix() == '_internal/assets/tests'):
            raise ValueError(f'Unexpected local file or folder {path}')
    probe = (root / 'bin/bb-probe.exe').read_bytes()
    for marker in (b'Credits and licenses', b'NVIDIA DLSS SDK', b'Supermedo',
                   b'Denoiser', b'rt_path_denoiser=', b'Active denoiser: DLSS Ray Reconstruction',
                   b'PT Quality', b'rt_quality=', b'Volumetric fog##pt', b'PT Water##pt',
                   b'Extra indirect light samples##pt', b'Extra rough reflection samples##pt',
                   b'Fog quality##pt', b'rt_fog_quality=', b'Coarse (fast)', b'Ultra (slowest)',
                   b'Disable player light##pt', b'Disable fill lights##pt', b'RT foliage',
                   b'Light through leaves##pt', b'Solid leaves for bounced light##pt',
                   b"Keep game's own fog##pt", b'rt_keep_game_fog=', b'Eye adaptation##pt',
                   b'Exposure compensation##pt', b'Depth-aware local exposure', b'Glare##pt',
                   b'Light sampling', b'Probabilistic', b'Stabilize rough reflections',
                   b'RT reflections', b'Metal reflections', b'Sharp metal highlights',
                   b'Light through glass', b'See-through glass', b'Glass refraction',
                   b'Full-res mirror reflections',
                   b'Foliage classification', b'Fog physics area', b'Fewer nearby fog layers',
                   b'Update still fog every other frame', b'rt_fog_rest=',
                   b'Update offscreen fog lighting less often', b'Parallel fog filter',
                   b'Post-processing', b'Hold for Original'):
        if marker not in probe:
            raise ValueError(f'Missing PT settings in bb-probe.exe ({marker!r})')
    for marker in (b'High-resolution fog##pt', b'Exposure meter', b'Compare classic exposure',
                   b'Marked glass only', b'Stagger mesh index checks',
                   b'rt_eye_histogram', b'rt_debug_classic_exposure'):
        if marker in probe:
            raise ValueError(f'Obsolete PT option in bb-probe.exe ({marker!r})')
    for marker in (b'World Editor', b'Water surface view', b'BB_CAPTURE_TRIGGER', b'BB_VIEW_LOG',
                   b'Reflection strength', b'Glass reflections', b'Glass grime',
                   b'Experimental light sampling', b'Stronger Realism contrast',
                   b'SHaRC', b'NRD-SH', b'ReSTIR GI',
                   b'Show local exposure gain map', b'Far haze density##pt',
                   b'BB_BENCH_EYE_LIMIT_FILE', b'BB_ROM_WATER_DIAG', b'RomWaterCapture', b'BB_RT_HANG_PROBE'):
        if marker in probe:
            raise ValueError(f'Developer build detected in package ({marker!r})')


if __name__ == '__main__':
    try:
        msys2_root = Path(sys.argv[2]).absolute() if len(sys.argv) > 2 else None
        check(Path(sys.argv[1]).absolute(), msys2_root)
    except (ValueError, OSError, csv.Error) as error:
        sys.exit(str(error))
    print('PT package layout and public renderer verified')
