"""Installed add-on (DLC) discovery: the folders the runtime lists as additional content.

A PS4 keeps additional content in `addcont/<TITLE_ID>/<label>/`, one folder per 16-character
entitlement label inside the title id it belongs to. The port reads the same layout from:

- `<game folder>/../addcont` — beside the game, the launcher's own layout;
- the `addcont` folder of the launcher's configured install folder (read from `settings.json`
  when `run.py` starts without the launcher; the launcher itself passes `EXMBO_ADDCONT_DIR`);
- `Games/PS4/addcont` in the home folder — the launcher's default install folder (and, before
  GitHub #13, the launcher's own folder on Windows);
- `Games/PS4/addcont` in the port folder, and in the current directory.

One addcont folder can hold several title ids: the EU (CUSA18683), US (CUSA18758) and Asia
(CUSA15006) releases of this game are the same content, and a title's param.sfo may link another
title id as a service
(`SERVICE_ID_ADDCONT_ADD_n`). The game's own title id is returned first; the rest follow, so an
add-on installed for the other release is still found.
"""
from pathlib import Path
import json
import re

# The title-id shape the releases and the launcher use (CUSA18683, CUSA18758, CUSA15006).
TITLE_ID = re.compile(r'^[A-Z]{4}[0-9]{5}$')


def settings_root(data):
    """`<install_dir>/addcont` from the launcher's `settings.json`, when it exists.

    The launcher passes this folder as `EXMBO_ADDCONT_DIR`; reading the setting here covers a
    start that bypasses the launcher. A missing, unreadable or non-string setting is no answer:
    the game's own folder and the historical games folders are still searched.
    """
    try:
        settings = json.loads((Path(data) / 'settings.json').read_text(encoding='utf-8'))
    except (OSError, ValueError):
        return None
    value = settings.get('install_dir') if isinstance(settings, dict) else None
    if not isinstance(value, str) or not value.strip():
        return None
    folder = Path(value.strip().strip('"'))
    if not folder.is_absolute():
        folder = Path.cwd() / folder
    addcont = folder / 'addcont'
    return addcont if addcont.is_dir() else None


def roots(base_game, port, home=None, cwd=None, extra=()):
    """The existing `addcont` folders, in the order they are read (duplicates removed)."""
    home = Path(home) if home is not None else Path.home()
    cwd = Path(cwd) if cwd is not None else Path.cwd()
    found = []
    for root in (Path(base_game).resolve().parent / 'addcont',
                 *extra,
                 home / 'Games' / 'PS4' / 'addcont',
                 Path(port) / 'Games' / 'PS4' / 'addcont',
                 cwd / 'Games' / 'PS4' / 'addcont'):
        try:
            if not root.is_dir():
                continue
            key = root.resolve()
        except OSError:
            continue
        if key not in [r.resolve() for r in found]:
            found.append(root)
    return found


def discover(base_game, title, port, home=None, cwd=None, extra=()):
    """Each `<addcont>/<TITLE_ID>` folder to read: the game's own title id first."""
    found, seen = [], set()
    for root in roots(base_game, port, home, cwd, extra):
        try:
            titles = [child for child in root.iterdir()
                      if child.is_dir() and TITLE_ID.match(child.name)]
        except OSError:
            continue
        # Own title id first, then the others in a stable order.
        titles.sort(key=lambda child: (child.name != title, child.name))
        for child in titles:
            try:
                key = child.resolve()
            except OSError:
                continue
            if key in seen:
                continue
            seen.add(key)
            found.append(child)
    return found


def expected(base_game, title):
    """Where an add-on folder has to go, for the message when none is installed."""
    return str(Path(base_game).resolve().parent / 'addcont' / (title or '<TITLE_ID>'))
