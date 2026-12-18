# Release asset gate

`asset-gate.py` is the fail-closed check that keeps game-derived data and private paths out of
release packages and public source exports. It runs on a staged directory, a ZIP, or a git-archive
tar (plain or compressed). The allow/deny data lives in `game-asset-manifest.json`; the manifest
contains hashes and short fingerprints only, never game bytes or game text.

Release mode rejects every package name containing `sanctuary`; after the internal rename no
name is allow-listed (`release_name_rules` in `game-asset-manifest.json` has an empty `allow`).

## Bump on every release (3 lines)

1. `version.txt` — the release the launcher bar and the log read (for example `0.8.0-rc13`); never `-dev`.
2. `launcher-rust/Cargo.toml` — keep the crate version as the source-build fallback; it may lag the release and is not the release identity.
3. The release tag (`v0.8.0-rc13`) and `EXMBO_RELEASE_TAG` — must name the same release as `version.txt`.

The shared gate's `ui_navigation::the_repository_version_txt_is_a_release_the_bar_can_show` fails on `-dev` or a tag that disagrees with `version.txt`. It runs in the cargo test stage; no extra gate mode.

## Use

```sh
# Release package / stage (default mode)
python3 -I packaging/release/asset-gate.py path/to/stage-or.zip

# Clean public source export: git archive, drop the manifest exclusions, gate tree + tar
EXTRA_MANIFEST=.agent-work/private-export-patterns.json \
    packaging/release/export-source.sh HEAD
```

Exit status is 0 for PASS, 1 for a policy violation, and 2 for a missing/malformed manifest or an
unreadable target. A missing gate or manifest is never treated as a skip.

The gate is wired into:

- `packaging/deck/build-portable.sh` before a stage is installed or announced (including the
  up-to-date shortcut);
- `packaging/windows/package.sh` after staging and before the ZIP is written (separate from
  `check_package.py`, which owns the Windows build-root/import checks);
- `packaging/linux/build.sh` after the AppDir is assembled, creating the pinned `.DirIcon` and
  `Robot-vs-exMBO` links, and before the AppImage/tarball are produced (covering both the portable
  and legacy host paths). The final AppDir is checked a second time once those links exist.

## What it checks

Release mode:

- denied paths (`assets/trophies/` and stray trophy JSON);
- an MBON patch XML where any `<Line>` has a `Pattern` attribute or lacks a 64-hex
  `OrigHash` and a positive `OrigLen` (`>= 1`). Authored `Address`/`Value`/`OrigHash` XML is
  allowed; the old file's exact bytes are also fingerprinted. The cleaned
  `tools/mbon_resolution_patches.py` is allowed, while its old embedded-byte version is still
  caught by fingerprint;
- the stale Diablo III title id `CUSA00243` in an `i18n.json`;
- denied blobs embedded in any file, including launcher/EXE/DLL/ELF bytes;
- development paths (`/mnt/`, `/home/` and `.agent-work` in contents and entry names). A small
  `content_dev_exemptions` list exempts exact files from the single generic marker they need
  (for example the vendored imgui TODO's `pagedown/home/end` is exempt from `/home/` only), in
  source mode only. The exemptions never cover the `--extra-manifest` overlay's markers and
  patterns, which are still applied to every file, exempt or not. `.agent-work` is allowed in
  source text only as a relative path or glob: absolute roots, Windows drive/UNC paths, `~`,
  `$HOME`/`%USERPROFILE%` forms and `/var/tmp` are violations;
- any symlink, unless its path is in `allow_symlinks`, its target is exactly the pinned target,
  and it stays inside the scanned root. The tracked links are `.DirIcon -> robot-vs-exmbo.png` and
  `Robot-vs-exMBO -> AppRun`. Directory symlinks are not supported; unreadable directories, files
  and archives fail closed with a violation or a clean exit 2;
- allow-listed generated/owner files only at their pinned SHA-256.

Source-export mode adds:

- generated/private paths (`.git/`, `out/`, `dist/`, `user/`, `launcher-rust/target/`,
  `.agent-work/`, logs, settings, keys, PKGs/eboot data);
- homelab `.lan` hostnames and private/LAN IP addresses in documentation;
- private-key and common API-token material.

## Source exports

`packaging/release/export-source.sh [REF] [OUT.tar.gz]` is the supported export path. It runs
`git archive REF` into private scratch, deletes every path matched by
`source_export.exclude_paths`, then runs the gate on the tree and on the resulting tarball.
Scratch and the default output live under `.build/source-export/`; `SOURCE_EXPORT_DIR`
overrides that root. `EXTRA_MANIFEST` is passed through for the owner's private patterns.

`source_export.exclude_paths` is a list of `{"pattern", "reason"}` entries for tracked files
that are deliberately not published (currently the three owner screenshot helpers under
`tools/` and the machine-local root `sanctuary.ini`). The gate treats an excluded path that is
still present in source mode as a violation, so a raw `git archive` cannot pass by accident;
the export script is what removes it.

## Private overlay manifest

Real hostnames, LAN IPs and workspace paths must not be committed. Keep them in an untracked
additive manifest, for example `.agent-work/private-export-patterns.json`:

```json
{
  "schema": 1,
  "source_export": {
    "doc_forbidden_patterns": [
      {"pattern": "private-host\\.example", "reason": "private host"},
      {"pattern": "\\b192\\.168\\.0\\.10\\b", "reason": "private LAN IP"}
    ],
    "forbidden_patterns": [
      {"pattern": "/mnt/Private/", "reason": "private workspace path"}
    ]
  },
  "content_dev_markers": ["/mnt/Private/"]
}
```

`--extra-manifest` is optional. If given, it must exist and be valid (missing/malformed is exit
2). Its lists are additive: `deny_paths`, `content_rules`, `content_dev_markers`,
`source_export.deny_paths`, `source_export.forbidden_patterns` and
`source_export.doc_forbidden_patterns`. Extra source patterns are applied to every text file,
not only documentation, and they are **not** covered by the tracked self-exemptions, so the
gate's own files are still checked for the owner's real details. `content_dev_exemptions` may
only name markers from the tracked `content_dev_markers`, never an overlay marker. The overlay
path is under `.agent-work`, which is denied in a source export, so it is never published.

The launcher art in `launcher-rust/assets/` and `launcher/robot-vs-exmbo*.png`
is the owner's original work; those paths are allow-listed by SHA-256 (the manifest reasons say
so). `assets/glyphs/mbon_xbox.spg` is accepted only at the reproducible generator hash
(`tools/brand/make_mbon_glyphs.py`).

## Manifest maintenance

The fingerprint windows are deliberately small:

- large denied files: 64-byte windows sampled at anchors every 4 KiB;
- short denied text: half-length windows at every offset.

Every candidate match is verified against the complete item's SHA-256 before it is reported, so a
short window cannot fail an unrelated binary. When a denied file legitimately changes (for
example, if a reviewer decides it should be allowed), update the manifest in the same review as
the source change; do not add a broad allow pattern.

## Tests

```sh
python3 -m unittest discover -s packaging/release -p 'test_*.py' -v
```

The tests use synthetic fixtures under `.agent-work/tmp`; they read no game data.
