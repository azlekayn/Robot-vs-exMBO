"""Run a script with `Path.symlink_to` failing, for the Wine test run.

Wine 10 reports success from CreateSymbolicLinkW but creates no directory entry, so the Python
steps would silently build an empty view. Raising here is what a Windows machine without the
symlink privilege does; it exercises the documented junction/mirror fallback on both sides.
"""
import runpy
import sys
from pathlib import Path


def _unavailable(self, target, target_is_directory=False):
    raise OSError(22, "symlinks are unavailable (simulated)")


Path.symlink_to = _unavailable
script = Path(sys.argv[1]).resolve()
sys.path.insert(0, str(script.parent))
sys.argv = [str(script), *sys.argv[2:]]
runpy.run_path(str(script), run_name="__main__")
