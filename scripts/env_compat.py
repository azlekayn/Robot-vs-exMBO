# SPDX-License-Identifier: GPL-2.0-or-later
"""The EXMBO_* names replaced SANCTUARY_*.

One call at start-up applies the rename rules to the environment and prints a single
deprecation note. The legacy entries are left in place: a wrapper or plugin that still reads
them keeps working. The rules are the same in every layer (C, Rust, Python and the shell):

* an EMPTY ``EXMBO_*`` value counts as unset, so a non-empty legacy value still applies;
* ``LAN`` is off when either spelling says ``0`` (the restrictive value wins);
* ``UPNP`` is on unless the setting or either spelling says ``0``;
* a security path (secret folder, room code, mods/plugins folder) must come from one spelling
  only: two different non-empty values are refused instead of silently choosing one.

`docs/env-compat.md` lists the variable classes; `src/env_compat_names.h` has every name.
"""
import sys

LEGACY = 'SANCTUARY_'
NEW = 'EXMBO_'

# A path that points at code or a secret. Both spellings may not disagree.
EXCLUSIVE = frozenset({
    'SECRET_DIR',
    'ROOM_CODE',
    'ROOM_CODES_FILE',
    'MODS_DIR',
    'PLUGINS_DIR',
})
# Safety switches: the restrictive value wins whichever spelling sets it.
LAN = 'LAN'
UPNP = 'UPNP'


class EnvConflict(RuntimeError):
    """Two spellings of a security path disagree; refuse instead of picking one."""


def _present(value):
    """A value that counts as set: not None and not empty (an empty EXMBO_* is unset)."""
    return value if value not in (None, '') else None


def _trim(value):
    return value.strip()


def _is_off(value):
    value = _present(value)
    return value is not None and _trim(value) == '0'


def resolve(suffix, environ):
    """The effective value of one variable, or None for unset. Raises EnvConflict."""
    new = NEW + suffix
    old = LEGACY + suffix
    new_value = _present(environ.get(new))
    old_value = _present(environ.get(old))
    if suffix in EXCLUSIVE:
        if new_value is not None and old_value is not None and new_value != old_value:
            raise EnvConflict(
                f'{new} and {old} are both set to different values; refusing to choose one. '
                'Unset one of them.'
            )
        return new_value if new_value is not None else old_value
    if suffix == LAN:
        if _is_off(new_value) or _is_off(old_value):
            return '0'
        return new_value if new_value is not None else old_value
    if suffix == UPNP:
        if _is_off(new_value) or _is_off(old_value):
            return '0'
        # On unless a spelling says 0; an unset pair has no opinion.
        return '1' if (new_value is not None or old_value is not None) else None
    return new_value if new_value is not None else old_value


def resolve_all(environ):
    """A new mapping with every rename rule applied; returns (mapping, legacy name count)."""
    out = dict(environ)
    legacy_suffixes = [key[len(LEGACY):] for key in environ if key.startswith(LEGACY)]
    suffixes = set(legacy_suffixes)
    # Normalise the safety switches and exclusive paths even when only the new name is set.
    suffixes.update(EXCLUSIVE)
    suffixes.update((LAN, UPNP))
    for suffix in suffixes:
        new = NEW + suffix
        effective = resolve(suffix, environ)
        if effective is None:
            out.pop(new, None)
        else:
            out[new] = effective
    # An empty EXMBO_* is unset everywhere, not just for the variables above.
    for key in [key for key, value in out.items() if key.startswith(NEW) and value == '']:
        out.pop(key, None)
    return out, len(legacy_suffixes)


def normalize(environ=None):
    """Apply the rename rules to `environ` (default: os.environ); return how many legacy names."""
    import os

    environ = os.environ if environ is None else environ
    resolved, count = resolve_all(environ)
    for key in list(environ):
        if key not in resolved:
            del environ[key]
    for key, value in resolved.items():
        environ[key] = value
    if count:
        print(
            'Note: SANCTUARY_* environment variables are deprecated; use EXMBO_* '
            '(old names still work).',
            file=sys.stderr,
            flush=True,
        )
    return count
