"""Per-game settings, by title id in sce_sys/param.sfo.

modules: bundled PRX files linked into the image (link_modules.py), in order; each is looked up in
         sce_module/, then at the root of the game folder (module_path).
env: default environment for the run (run.py); a value already set wins.
"""
from pathlib import Path

import game_files

# Mobile Suit Gundam Extreme VS. Maxi Boost ON (CUSA18683 EU, CUSA18758 US, CUSA15006 Asia;
# 1.00 + update 1.15).
# Bandai Namco's own VDK::FWK engine, native C++ (no scripting VM). It ships its PSN toolkit
# (libSceNpToolkit2.prx), and the SUITE/NP init runs early, so the module is linked. Audio is Ajm
# batch decode (AT9/MP3) plus nus3 banks; the intro movie is AvPlayer. Development target is the
# 1.15 update over the 1.00 base (EXMBO_PATCH_DIR).
MBON = {
    'name': 'Mobile Suit Gundam Extreme VS. Maxi Boost ON',
    'modules': ('libc.prx', 'libSceFios2.prx', 'libSceNpToolkit2.prx'),
    # The engine drains the GPU at the end of every frame (sceGnmSubmitDone); with a FIFO
    # swapchain that wait includes the display. Mailbox presents and no end-of-frame drain: the
    # next submit waits instead. Render resolutions: patches/MBON.xml sizes the 3D scene; the game
    # scales it to its 1080p picture (menus, HUD). 4K overflows the GPU address library (guest
    # 0x7af7e). No mouse control in the game: the cursor stays free and visible (menu clicks).
    'env': {'EXMBO_VSYNC': '0', 'EXMBO_SUBMITDONE_IDLE': '0', 'EXMBO_MOUSE_FREE': '1',
            'EXMBO_ALLOWED_RESOLUTIONS': 'native;720p;900p;1440p;1800p'},
}

# MBON: EU CUSA18683, US CUSA18758 and Asia CUSA15006 share the 1.15 executable's code at
# every patched site.
PROFILES = {
    'CUSA18683': MBON,
    'CUSA18758': MBON,
    'CUSA15006': MBON,
}
DEFAULT = {'name': None, 'modules': ('libc.prx', 'libSceFios2.prx')}


def sfo_values(game, *, lower=None):
    """The values of a game folder's param.sfo ({} when it cannot be read)."""
    try:
        from prepare import sfo
        return sfo(game_files.file(game, 'sce_sys/param.sfo', lower=lower).read_bytes())
    except (OSError, ValueError, ImportError, TypeError):
        return {}


def title_id(game, *, lower=None):
    """TITLE_ID of a game folder, or None."""
    return sfo_values(game, lower=lower).get('TITLE_ID')


def module_path(game, name, *, lower=None):
    """Where a bundled module is: sce_module/, or the folder's root (/app0/dlcldr.prx), or None."""
    for relative in (Path('sce_module') / name, Path(name)):
        path = game_files.find(game, relative, lower=lower)
        if path:
            return path
    return None


def profile(game, *, lower=None):
    """The profile of a game folder (DEFAULT for a title id this port does not know)."""
    values = sfo_values(game, lower=lower)
    found = PROFILES.get(values.get('TITLE_ID') or '', DEFAULT)
    # Only modules the dump actually ships are linked.
    modules = tuple(m for m in found['modules'] if module_path(game, m, lower=lower))
    return {**found, 'modules': modules}
