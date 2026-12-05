"""One Win32 path-alias rule for the updater, PKG extractor and download fetchers.

Win32 strips trailing dots and spaces from a component and treats console/device stems
specially. It also folds compatibility characters (superscript digits, fullwidth letters and
digits) before that check, so `COM¹` and `ＬＰＴ²` alias `COM1`/`LPT2`. Apply NFKC first, then
compare the stem before the first dot with the reserved device names.
"""
import unicodedata

# Device names that Win32 reserves, including the console pseudo-devices.
RESERVED_DEVICE_NAMES = frozenset(
    {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"}
    | {f"COM{i}" for i in range(1, 10)}
    | {f"LPT{i}" for i in range(1, 10)}
)


def windows_alias(part):
    """True when `part` is a Win32 device alias or is normalized to a different name.

    NFKC turns `COM¹` into `COM1`, `ＬＰＴ²` into `LPT2`, and fullwidth punctuation into ASCII.
    A trailing dot/space (also after folding) is an alias because Win32 strips it; a stem with
    trailing dots/spaces before the extension is stripped too (`CON .txt` aliases `CON`).
    """
    if not isinstance(part, str) or not part:
        return False
    folded = unicodedata.normalize("NFKC", part)
    if folded.endswith((".", " ")):
        return True
    stem = folded.split(".", 1)[0].rstrip(" .").upper()
    return stem in RESERVED_DEVICE_NAMES
