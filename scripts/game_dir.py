"""Locate the game for both the shell and Python runners."""
import os
from pathlib import Path
import sys


def find_game_dir(port, data, env):
    """Read the developer setting relative to the writable data directory."""
    if env.get('BB_GAME_DIR'):
        return port / env['BB_GAME_DIR']
    setting = data / 'out' / 'game-dir.txt'
    try:
        configured = setting.read_text(encoding='utf-8-sig').rstrip('\r\n')
    except FileNotFoundError:
        configured = ''
    if configured:
        if any(character in configured for character in '\r\n\0'):
            raise ValueError(f'{setting} must contain one game directory path.')
        return data / configured
    # Match the Windows runner's retail-region search, preferring the original default.
    from patches import BLOODBORNE_IDS
    for title in sorted(BLOODBORNE_IDS, key=lambda title: (title != 'CUSA03173', title)):
        sibling = port.parent / title
        if (sibling / 'eboot.bin').is_file():
            return sibling
    return port.parent / 'CUSA03173'


def checked_game_dir(port, data, env):
    game = find_game_dir(port, data, env)
    if not (game / 'eboot.bin').is_file():
        raise ValueError(f'No eboot.bin in {game}. Select the game folder in the launcher, '
                         f'set BB_GAME_DIR, or put the path in {data / "out" / "game-dir.txt"}.')
    return game


def owned_overlay(view, game):
    """A mod view must be separate from the game, including through aliases."""
    return (view.name.startswith('mod-game-') and not view.is_symlink()
            and not (hasattr(view, 'is_junction') and view.is_junction())
            and not view.resolve().is_relative_to(game.resolve())
            and not game.resolve().is_relative_to(view.resolve()))


if __name__ == '__main__':
    try:
        if sys.argv[1] == 'resolve':
            # A forward-slash Windows path also works when handed back to Git Bash.
            print(checked_game_dir(Path.cwd(), Path(sys.argv[2]), os.environ).as_posix())
        elif sys.argv[1] == 'cleanup':
            overlay, original = map(Path, sys.argv[2:])
            if owned_overlay(overlay, original):
                from mods import remove_overlay
                remove_overlay(overlay, original)
        elif sys.argv[1] == 'is-overlay':
            sys.exit(0 if owned_overlay(*map(Path, sys.argv[2:])) else 1)
    except (OSError, ValueError) as error:
        sys.exit(str(error))
