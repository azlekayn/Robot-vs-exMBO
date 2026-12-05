#!/usr/bin/env python3
"""Fail-closed game-asset gate for release packages and clean source exports.

The manifest next to this file is the reviewable allow/deny list. It contains hashes and
short fingerprints, never game bytes or game text. The gate works on a staged directory, a
ZIP, or a git-archive tar (plain or compressed) and fails closed when the manifest is missing
or malformed.

Two modes:

* release (default) - package/stage contents. Denies game-derived paths, embedded denied
  blobs, and development paths.
* source - clean public source export. Adds generated/private paths, homelab hostnames and
  LAN IPs in text, and secret material.

Run: packaging/release/asset-gate.py [--mode release|source] [--manifest FILE]
     [--extra-manifest FILE] TARGET

The optional extra manifest is additive and is not exported: put user-specific hostnames, IPs
or paths in an untracked file (for example .agent-work/private-export-patterns.json) and pass
it with --extra-manifest. Extra patterns are checked even in files that are exempt from the
tracked generic rules, so the gate's own files are still scanned for real private details.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import sys
import tarfile
import urllib.parse
import zipfile
from dataclasses import dataclass, field
from pathlib import Path

HERE = Path(__file__).resolve().parent
DEFAULT_MANIFEST = HERE / "game-asset-manifest.json"
DIGEST_BYTES = 16
BLOB_WINDOW = 64
BLOB_ANCHOR_STEP = 4096
DOC_PATH_RE = re.compile(r"(^|/)(README[^/]*|CONTRIBUTING[^/]*|.*\.md|.*\.txt)$", re.IGNORECASE)
MBON_LINE_RE = re.compile(rb"<Line\b[^>]*>", re.IGNORECASE | re.DOTALL)
MBON_ORIG_HASH_RE = re.compile(rb"\bOrigHash\s*=\s*\"sha256:[0-9a-fA-F]{64}\"", re.IGNORECASE)
MBON_ORIG_LEN_RE = re.compile(rb"\bOrigLen\s*=\s*\"[1-9][0-9]*\"", re.IGNORECASE)
MBON_PATTERN_RE = re.compile(rb"\bPattern\s*=", re.IGNORECASE)


def digest(data: bytes) -> str:
    return hashlib.blake2b(data, digest_size=DIGEST_BYTES).hexdigest()


def _windows(data: bytes, window: int, anchors: list[int]) -> dict[str, list[int]]:
    """Hashes of the windows a scanner can hit, with their offsets in the denied item.

    For each anchor A, every window A..A+window-1 is stored. A scanner hashes aligned
    windows of `window` bytes; if the blob/string starts at an arbitrary offset, the first
    aligned window after it is one of these windows. The offset map lets the scanner verify
    the complete item by SHA-256 before reporting, so short text windows cannot cause a
    false positive on unrelated binary data.
    """
    seen: dict[str, list[int]] = {}
    for anchor in anchors:
        for delta in range(window):
            off = anchor + delta
            if off < 0 or off + window > len(data):
                continue
            seen.setdefault(digest(data[off : off + window]), []).append(off)
    return {h: sorted(set(offs)) for h, offs in sorted(seen.items())}


def fingerprint_blob(data: bytes) -> dict:
    window = min(BLOB_WINDOW, len(data))
    if window < 2:
        window = max(1, len(data))
    last = max(0, len(data) - window)
    anchors = list(range(0, last + 1, BLOB_ANCHOR_STEP))
    if not anchors or anchors[-1] != last:
        anchors.append(last)
    return {
        "label": "",
        "reason": "",
        "size": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "window": window,
        "hash_offsets": _windows(data, window, anchors),
    }


def fingerprint_text(data: bytes) -> dict:
    # One shared 8-byte window keeps every ordinary trophy/i18n string in a single scan; a
    # string shorter than 16 bytes falls back to half its length (alignment still works).
    window = 8 if len(data) >= 16 else max(2, len(data) // 2)
    if window > len(data):
        window = len(data)
    # Every offset, not only 0..window-1, so a matching window can be verified against the
    # complete text with SHA-256 before it is reported.
    anchors = list(range(0, max(0, len(data) - window) + 1))
    return {
        "label": "",
        "reason": "",
        "size": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "window": window,
        "hash_offsets": _windows(data, window, anchors or [0]),
    }


def _sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


_LETTER = re.compile(rb"[A-Za-z]")

# `.agent-work` is a project-relative scratch name. An absolute, Windows, UNC or home-rooted
# form is a host path and must fail, even though the bare name is allowed in source text.
# `$PWD/.agent-work`, `*/.agent-work` and `foo/.agent-work` stay allowed: they are relative
# expressions or globs, not literal host paths.
_ABSOLUTE_AGENT_WORK = re.compile(
    rb"""(?ix)
    # A path token must start at the beginning of the text or after a separator/open quote.
    # A '/' directly after a variable ("$REPO/.agent-work") is a relative expression and is
    # intentionally not a match.
    (?:^|[\s"'(=:,;])
    (?:
        [A-Za-z]:[\\/]                    # C:\ or C:/
      | \\\\                            # \\server\share
      | //                                 # protocol-relative or bare //
      | ~[A-Za-z0-9._-]*[\\/]              # tilde-rooted (.agent-work)
      | %[A-Za-z_][A-Za-z0-9_]*%[\\/]     # %LOCALAPPDATA%\...
      | \$\{?HOME\}?[\\/]                 # home-variable-rooted
      | /                                  # /var/tmp, /mnt, /home, or the bare root
    )
    # Stay inside one path token: a second absolute path in the same (whitespace-stripped)
    # line must not let the match run across it to a later `.agent-work` mention.
    [A-Za-z0-9._/\\~%+-]*?
    \.agent-work
    """
)


def _two_words_glued(text: bytes, start: int, end: int) -> bool:
    """A whitespace-stripped hit flanked by letters is two words glued together."""
    before = text[start - 1 : start] if start else b""
    after = text[end : end + 1]
    return bool(_LETTER.match(before) and _LETTER.match(after))


def _norm(name: str) -> str:
    name = name.replace("\\", "/")
    while name.startswith("./"):
        name = name[2:]
    return name


def _looks_text(data: bytes) -> bool:
    sample = data[:4096]
    if b"\x00" in sample:
        return False
    try:
        sample.decode("utf-8")
    except UnicodeDecodeError:
        return False
    return True


def _matches_suffix(name: str, suffix: str) -> bool:
    n = "/" + _norm(name).lstrip("/")
    s = suffix.strip("/")
    return n == "/" + s or n.endswith("/" + s)


def _compile_content_rules(items: list[dict]) -> list[tuple[re.Pattern[str], re.Pattern[bytes] | None, str | None, str]]:
    rules = []
    for item in items:
        path_re = re.compile(item["path"], re.IGNORECASE)
        data_re = (
            re.compile(item["pattern"].encode(), re.IGNORECASE)
            if item.get("pattern")
            else None
        )
        validator = item.get("validator")
        if data_re is None and validator is None:
            raise ManifestError("content rule needs pattern or validator")
        rules.append((path_re, data_re, validator, item.get("reason", "forbidden content")))
    return rules


def _compile_source_patterns(items: list[dict]) -> list[tuple[re.Pattern[bytes], str]]:
    return [
        (re.compile(item["pattern"].encode(), re.IGNORECASE), item["reason"])
        for item in items
    ]


@dataclass
class Violation:
    path: str
    reason: str


@dataclass
class Report:
    target: str
    violations: list[Violation] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)

    def fail(self, path: str, reason: str) -> None:
        self.violations.append(Violation(path, reason))


class ManifestError(Exception):
    pass


@dataclass
class Manifest:
    deny_paths: list[tuple[re.Pattern[str], str]]
    source_deny_paths: list[tuple[re.Pattern[str], str]]
    allow_files: list[dict]
    denied: list[dict]
    dev_path_markers: list[str]
    content_dev_markers: list[str]
    content_dev_exempt_paths: list[re.Pattern[str]]
    content_dev_exemptions: list[tuple[re.Pattern[str], frozenset[str]]]
    dev_path_re: re.Pattern[str]
    source: dict
    content_rules: list[tuple[re.Pattern[str], re.Pattern[bytes] | None, str | None, str]]
    text_exempt_paths: list[re.Pattern[str]]
    source_exempt_paths: list[re.Pattern[str]]
    allow_symlinks: dict[str, str]
    source_exclude_paths: list[tuple[re.Pattern[str], str]]
    extra_deny_paths: list[tuple[re.Pattern[str], str]]
    extra_source_deny_paths: list[tuple[re.Pattern[str], str]]
    extra_content_rules: list[tuple[re.Pattern[str], re.Pattern[bytes] | None, str | None, str]]
    extra_content_dev_markers: list[str]
    extra_source_patterns: list[tuple[re.Pattern[bytes], str]]
    extra_doc_patterns: list[tuple[re.Pattern[bytes], str]]
    release_name_rules: list[tuple[re.Pattern[str], list[re.Pattern[str]], str]]
    release_user_strings: list[tuple[re.Pattern[str], re.Pattern[str], str, tuple[str, ...]]]

    @classmethod
    def load(cls, path: Path, extra_path: Path | None = None) -> "Manifest":
        try:
            raw = json.loads(path.read_text(encoding="utf-8"))
        except FileNotFoundError as exc:
            raise ManifestError(f"manifest not found: {path}") from exc
        except (OSError, UnicodeError, json.JSONDecodeError) as exc:
            raise ManifestError(f"cannot read manifest {path}: {exc}") from exc
        if not isinstance(raw, dict) or raw.get("schema") != 1:
            raise ManifestError("manifest schema must be 1")
        extra_raw: dict = {}
        if extra_path is not None:
            try:
                extra_raw = json.loads(extra_path.read_text(encoding="utf-8"))
            except FileNotFoundError as exc:
                raise ManifestError(f"extra manifest not found: {extra_path}") from exc
            except (OSError, UnicodeError, json.JSONDecodeError) as exc:
                raise ManifestError(f"cannot read extra manifest {extra_path}: {exc}") from exc
            if not isinstance(extra_raw, dict) or extra_raw.get("schema") != 1:
                raise ManifestError("extra manifest schema must be 1")
        try:
            deny_paths = [
                (re.compile(item["pattern"], re.IGNORECASE), item.get("reason", "denied path"))
                for item in raw["deny_paths"]
            ]
            source = dict(raw.get("source_export", {}))
            source_deny_paths = [
                (re.compile(item["pattern"], re.IGNORECASE), item.get("reason", "denied path"))
                for item in source.get("deny_paths", [])
            ]
            source_exclude_paths = [
                (
                    re.compile(item["pattern"], re.IGNORECASE),
                    item.get("reason", "excluded from source export"),
                )
                for item in source.get("exclude_paths", [])
            ]
            allow_files = list(raw.get("allow_files", []))
            denied = list(raw.get("denied_blobs", [])) + list(raw.get("denied_text", []))
            markers = list(raw["dev_path_markers"])
            content_markers = list(raw.get("content_dev_markers", markers))
            content_dev_exempt_paths = [
                re.compile(item, re.IGNORECASE)
                for item in raw.get("content_dev_exempt_paths", [])
            ]
            content_dev_exemptions = []
            for item in raw.get("content_dev_exemptions", []):
                if not isinstance(item, dict):
                    raise ManifestError("content_dev_exemptions entries must be objects")
                pattern = re.compile(item["path"], re.IGNORECASE)
                names = item.get("markers")
                if not isinstance(names, list) or not names or not all(
                    isinstance(name, str) and name for name in names
                ):
                    raise ManifestError(
                        f"content_dev_exemptions {item.get('path')!r} needs a non-empty markers list"
                    )
                # Only the tracked generic markers may be exempted; the private overlay's
                # markers must keep applying to every file, exempt or not.
                unknown = [name for name in names if name not in content_markers]
                if unknown:
                    raise ManifestError(
                        f"content_dev_exemptions {item.get('path')!r} names markers that are "
                        f"not in content_dev_markers: {unknown}"
                    )
                content_dev_exemptions.append((pattern, frozenset(names)))
            content_rules = _compile_content_rules(raw.get("content_rules", []))
            text_exempt_paths = [
                re.compile(item, re.IGNORECASE) for item in raw.get("text_exempt_paths", [])
            ]
            source_exempt_paths = [
                re.compile(item, re.IGNORECASE) for item in raw.get("source_exempt_paths", [])
            ]
            raw_symlinks = raw.get("allow_symlinks", {})
            if not isinstance(raw_symlinks, dict):
                raise ManifestError("allow_symlinks must be an object of path -> exact target")
            allow_symlinks: dict[str, str] = {}
            for link, target in raw_symlinks.items():
                if not isinstance(link, str) or not isinstance(target, str) or not target:
                    raise ManifestError("allow_symlinks needs string path -> non-empty target")
                target_path = Path(target)
                if target_path.is_absolute() or ".." in target_path.parts:
                    raise ManifestError(
                        f"allow_symlinks target must stay inside the root: {link} -> {target}"
                    )
                allow_symlinks[link.strip("/")] = target
            extra_source = dict(extra_raw.get("source_export", {}))
            extra_deny_paths = [
                (re.compile(item["pattern"], re.IGNORECASE), item.get("reason", "denied path"))
                for item in extra_raw.get("deny_paths", [])
            ]
            extra_source_deny_paths = [
                (re.compile(item["pattern"], re.IGNORECASE), item.get("reason", "denied path"))
                for item in extra_source.get("deny_paths", [])
            ]
            extra_content_rules = _compile_content_rules(extra_raw.get("content_rules", []))
            extra_content_dev_markers = list(
                extra_raw.get("content_dev_markers", extra_raw.get("dev_path_markers", []))
            )
            extra_source_patterns = _compile_source_patterns(
                extra_source.get("forbidden_patterns", [])
            )
            extra_doc_patterns = _compile_source_patterns(
                extra_source.get("doc_forbidden_patterns", [])
            )
            release_name_rules = [
                (
                    re.compile(item["pattern"], re.IGNORECASE),
                    [re.compile(allow, re.IGNORECASE) for allow in item.get("allow", [])],
                    item.get("reason", "user-visible name uses the old product name"),
                )
                for item in raw.get("release_name_rules", [])
            ]
            release_user_strings = [
                (
                    # Case-sensitive: the user-visible name is `SanctuaryPort`; lower-case
                    # internal names such as `sanctuaryport-launcher` are not titles.
                    re.compile(item["pattern"]),
                    re.compile(item["files"], re.IGNORECASE),
                    item.get("reason", "user-visible string uses the old product name"),
                    tuple(item.get("allow_suffixes", [])),
                )
                for item in raw.get("release_user_strings", [])
            ]
        except (KeyError, TypeError, re.error) as exc:
            raise ManifestError(f"malformed manifest {path}: {exc}") from exc
        if not markers:
            raise ManifestError("dev_path_markers must not be empty")
        dev_re = re.compile(
            r"(^|/)\.agent-work(/|$)|(^|/)(?:mnt|home)(/|$)", re.IGNORECASE
        )
        for entry in denied:
            if (
                not entry.get("label")
                or not entry.get("hash_offsets")
                or not entry.get("window")
                or not entry.get("size")
                or not entry.get("sha256")
            ):
                raise ManifestError("every denied item needs label, size, sha256, window and hash_offsets")
            try:
                for h in entry["hash_offsets"]:
                    bytes.fromhex(h)
            except (TypeError, ValueError) as exc:
                raise ManifestError(f"bad fingerprint hash in {entry.get('label')}") from exc
        return cls(
            deny_paths,
            source_deny_paths,
            allow_files,
            denied,
            markers,
            content_markers,
            content_dev_exempt_paths,
            content_dev_exemptions,
            dev_re,
            source,
            content_rules,
            text_exempt_paths,
            source_exempt_paths,
            allow_symlinks,
            source_exclude_paths,
            extra_deny_paths,
            extra_source_deny_paths,
            extra_content_rules,
            extra_content_dev_markers,
            extra_source_patterns,
            extra_doc_patterns,
            release_name_rules,
            release_user_strings,
        )


class Scanner:
    def __init__(self, manifest: Manifest, mode: str):
        self.manifest = manifest
        self.mode = mode
        self.by_window: dict[int, dict[str, list[tuple[dict, int]]]] = {}
        for entry in manifest.denied:
            table = self.by_window.setdefault(int(entry["window"]), {})
            for h, offsets in entry["hash_offsets"].items():
                for offset in offsets:
                    table.setdefault(h, []).append((entry, int(offset)))
        self.allow_by_suffix: dict[str, dict] = {}
        for entry in manifest.allow_files:
            self.allow_by_suffix[entry["suffix"].strip("/")] = entry
        self.source_patterns = self._compile_source_patterns(
            manifest.source.get("forbidden_patterns", [])
        )
        self.doc_patterns = self._compile_source_patterns(
            manifest.source.get("doc_forbidden_patterns", [])
        )
        self.secret_path_re = self._compile_secret_paths(manifest.source)

    @staticmethod
    def _compile_source_patterns(items: list[dict]) -> list[tuple[re.Pattern[bytes], str]]:
        patterns: list[tuple[re.Pattern[bytes], str]] = []
        for item in items:
            patterns.append((re.compile(item["pattern"].encode(), re.IGNORECASE), item["reason"]))
        return patterns

    @staticmethod
    def _compile_secret_paths(source: dict) -> re.Pattern[str] | None:
        patterns = source.get("secret_paths", [])
        if not patterns:
            return None
        return re.compile("|".join(f"(?:{p})" for p in patterns), re.IGNORECASE)

    def _allowed(self, name: str, data: bytes, report: Report) -> bool:
        for suffix, entry in self.allow_by_suffix.items():
            if _matches_suffix(name, suffix):
                want = entry.get("sha256", "")
                got = _sha256(data)
                if got != want:
                    report.fail(
                        name,
                        f"allow-listed {entry.get('reason', 'file')} has unexpected hash "
                        f"{got} (want {want})",
                    )
                    return True
                return True
        return False

    def _check_user_strings(self, name: str, data: bytes, report: Report) -> bool:
        """The old product name in a user-visible string, not just in a file name.

        Window titles in PE resources and the version info are UTF-16; .desktop/i18n files are
        UTF-8. Code strings that name a legacy executable or desktop entry (the updater and the
        desktop cleanup read them) are allowed by suffix; a standalone title is not.
        """
        if self.mode != "release":
            return False
        for pattern, files, reason, suffixes in self.manifest.release_user_strings:
            if not files.search(name):
                continue
            for encoding in (("utf-8", "ignore"), ("utf-16-le", "ignore")):
                text = data.decode(*encoding)
                for match in pattern.finditer(text):
                    tail = text[match.end():]
                    if any(tail.startswith(suffix) for suffix in suffixes):
                        continue
                    report.fail(
                        _norm(name),
                        f"user-visible string uses the old product name: {reason}",
                    )
                    return True
        return False

    def _check_path(self, name: str, report: Report) -> bool:
        norm = _norm(name)
        if self.mode == "release":
            for pattern, allow, reason in self.manifest.release_name_rules:
                if pattern.search(norm) and not any(a.search(norm) for a in allow):
                    report.fail(norm, f"user-visible name uses the old product name: {reason}")
                    return False
        patterns = list(self.manifest.deny_paths) + list(self.manifest.extra_deny_paths)
        if self.mode == "source":
            patterns += self.manifest.source_deny_paths
            patterns += self.manifest.extra_source_deny_paths
            for pattern, reason in self.manifest.source_exclude_paths:
                if pattern.search(norm):
                    report.fail(
                        norm,
                        f"source-export excluded path (run packaging/release/export-source.sh): {reason}",
                    )
                    return False
        for pattern, reason in patterns:
            if pattern.search(norm):
                report.fail(norm, f"denied path: {reason}")
                return False
        if self.manifest.dev_path_re.search(norm):
            report.fail(norm, "development path in package")
            return False
        if self.mode == "source" and self.secret_path_re and self.secret_path_re.search(norm):
            report.fail(norm, "private key/secret path in source export")
            return False
        return True

    @staticmethod
    def _mbon_lines_invalid(data: bytes) -> bool:
        for line in MBON_LINE_RE.findall(data):
            if MBON_PATTERN_RE.search(line):
                return True
            if not MBON_ORIG_HASH_RE.search(line) or not MBON_ORIG_LEN_RE.search(line):
                return True
        return False

    def _check_content_rules(self, name: str, data: bytes, report: Report) -> bool:
        rules = list(self.manifest.content_rules) + list(self.manifest.extra_content_rules)
        for path_re, data_re, validator, reason in rules:
            if not path_re.search(name):
                continue
            if validator == "mbon_lines":
                if self._mbon_lines_invalid(data):
                    report.fail(name, reason)
                    return True
            elif data_re is not None and data_re.search(data):
                report.fail(name, reason)
                return True
        return False

    def _symlink_allowed(self, name: str) -> str | None:
        for path, pinned_target in self.manifest.allow_symlinks.items():
            if _matches_suffix(name, path):
                return pinned_target
        return None

    def _symlink_target_ok(self, name: str, target: str, report: Report, root: Path | None = None) -> bool:
        norm = _norm(name)
        expected = self._symlink_allowed(norm)
        if expected is None:
            report.fail(norm, f"symlink not allowed: -> {target}")
            return False
        if target != expected:
            report.fail(norm, f"symlink target {target!r} is not the pinned {expected!r}")
            return False
        target_path = Path(target)
        if target_path.is_absolute() or ".." in target_path.parts:
            report.fail(norm, f"symlink escapes the package root: -> {target}")
            return False
        if root is not None:
            resolved = (Path(root) / target).resolve()
            try:
                resolved.relative_to(Path(root).resolve())
            except ValueError:
                report.fail(norm, f"symlink escapes the package root: -> {target}")
                return False
        return True

    @staticmethod
    def _source_variants(data: bytes) -> list[tuple[bytes, bool]]:
        # Cheap accidental-leak normalisation only: percent-decoding plus line-break and
        # whitespace collapsing. Arbitrary obfuscation (base64, character splitting) is out
        # of scope; the README states that threat model. The flag marks the variant that
        # deletes all whitespace: it can glue two unrelated words into one, which can then
        # look like a private marker, so those hits need the boundary check below.
        variants: list[tuple[bytes, bool]] = []
        for base in (data, urllib.parse.unquote_to_bytes(data)):
            for candidate, glued in (
                (base, False),
                (re.sub(rb"[\r\n]+", b"", base), False),
                (re.sub(rb"[ \t\r\n\f\v]+", b" ", base), False),
                (re.sub(rb"\s+", b"", base), True),
            ):
                if all(candidate != seen for seen, _ in variants):
                    variants.append((candidate, glued))
        return variants

    @staticmethod
    def _variant_hit(needle: bytes, variants: list[tuple[bytes, bool]]) -> bool:
        """True when *needle* occurs in a variant; glued words do not count as a hit."""
        for candidate, glued in variants:
            start = candidate.find(needle)
            while start != -1:
                if not glued or not _two_words_glued(candidate, start, start + len(needle)):
                    return True
                start = candidate.find(needle, start + 1)
        return False

    @staticmethod
    def _pattern_hit(pattern: re.Pattern[bytes], variants: list[tuple[bytes, bool]]) -> bool:
        for candidate, glued in variants:
            for match in pattern.finditer(candidate):
                if not glued or not _two_words_glued(candidate, match.start(), match.end()):
                    return True
        return False

    def _scan_content(self, name: str, data: bytes, report: Report) -> None:
        is_text = _looks_text(data)
        text_variants = (
            self._source_variants(data)
            if self.mode == "source" and is_text
            else [(data, False)]
        )
        exempt_dev = any(p.search(name) for p in self.manifest.content_dev_exempt_paths)
        markers = [] if exempt_dev else list(self.manifest.content_dev_markers)
        if self.mode == "source" and is_text:
            # Marker-scoped exemptions: a vendored file may need "/home/" for its own docs and
            # nothing else. They never cover the private overlay's markers, and they apply to
            # source text only, so a shipped file is still checked in release mode.
            exempt_markers = set()
            for pattern, names in self.manifest.content_dev_exemptions:
                if pattern.search(name):
                    exempt_markers |= names
            if exempt_markers:
                markers = [m for m in markers if m not in exempt_markers]
            # ".agent-work" is a project-relative scratch directory, not a host path. Build
            # scripts, tests and docs may name it; the absolute forms are rejected below.
            markers = [m for m in markers if m != ".agent-work"]
        markers += [m for m in self.manifest.extra_content_dev_markers if m not in markers]
        for marker in markers:
            needle = marker.encode()
            if self._variant_hit(needle, text_variants):
                report.fail(name, f"contains development path marker {marker!r}")
                break
        if len(data) >= 8:
            exempt_text = any(p.search(name) for p in self.manifest.text_exempt_paths)
            for entry in self.manifest.denied:
                if exempt_text and entry.get("kind") == "text":
                    continue
                if len(data) == entry.get("size") and _sha256(data) == entry.get("sha256"):
                    report.fail(name, f"is the denied {entry['label']}")
                    return
            for window, table in self.by_window.items():
                if len(data) < window:
                    continue
                hit_entries: set[str] = set()
                for off in range(0, len(data) - window + 1, window):
                    for entry, denied_off in table.get(digest(data[off : off + window]), []):
                        if exempt_text and entry.get("kind") == "text":
                            continue
                        key = entry["sha256"]
                        if key in hit_entries:
                            continue
                        start = off - denied_off
                        size = int(entry["size"])
                        if start < 0 or start + size > len(data):
                            continue
                        if _sha256(data[start : start + size]) != entry["sha256"]:
                            continue
                        hit_entries.add(key)
                        report.fail(name, f"embeds denied {entry['label']} at offset {start}")
        if self.mode == "source" and is_text:
            if any(_ABSOLUTE_AGENT_WORK.search(candidate) for candidate, _ in text_variants):
                report.fail(name, "contains an absolute .agent-work path")
            exempt_source = any(
                p.search(name) for p in self.manifest.source_exempt_paths
            )
            if not exempt_source:
                for pattern, reason in self.source_patterns:
                    if self._pattern_hit(pattern, text_variants):
                        report.fail(name, reason)
                        break
                if DOC_PATH_RE.search(name):
                    for pattern, reason in self.doc_patterns:
                        if self._pattern_hit(pattern, text_variants):
                            report.fail(name, reason)
                            break
            # Extra/private patterns are not covered by the tracked self-exemptions: a real
            # user hostname/IP/path must be caught even in the gate's own files.
            for pattern, reason in self.manifest.extra_source_patterns:
                if self._pattern_hit(pattern, text_variants):
                    report.fail(name, reason)
                    break
            for pattern, reason in self.manifest.extra_doc_patterns:
                if self._pattern_hit(pattern, text_variants):
                    report.fail(name, reason)
                    break

    def scan_bytes(self, name: str, data: bytes, report: Report) -> None:
        norm = _norm(name)
        if not self._check_path(norm, report):
            return
        if self._check_user_strings(norm, data, report):
            return
        if self._allowed(norm, data, report):
            return
        if self._check_content_rules(norm, data, report):
            return
        self._scan_content(norm, data, report)

    def scan_dir(self, root: Path, report: Report) -> None:
        def onerror(err: OSError) -> None:
            name = getattr(err, "filename", None) or str(root)
            try:
                rel = str(Path(name).relative_to(root))
            except ValueError:
                rel = str(name)
            report.fail(rel, f"cannot read directory: {err.strerror or err}")

        for dirpath, dirnames, filenames in os.walk(root, onerror=onerror, followlinks=False):
            dirnames.sort()
            filenames.sort()
            for d in list(dirnames):
                p = Path(dirpath) / d
                if p.is_symlink():
                    rel = str(p.relative_to(root))
                    target = os.readlink(p)
                    if self._symlink_target_ok(rel, target, report, root):
                        report.fail(rel, "directory symlink is not supported")
                    dirnames.remove(d)
            for f in filenames:
                p = Path(dirpath) / f
                rel = str(p.relative_to(root))
                if p.is_symlink():
                    target = os.readlink(p)
                    if self._symlink_target_ok(rel, target, report, root):
                        try:
                            data = p.resolve().read_bytes()
                        except OSError as exc:
                            report.fail(rel, f"cannot read symlink target: {exc}")
                            continue
                        self.scan_bytes(rel, data, report)
                    continue
                try:
                    data = p.read_bytes()
                except OSError as exc:
                    report.fail(rel, f"cannot read: {exc}")
                    continue
                self.scan_bytes(rel, data, report)

    def scan_zip(self, path: Path, report: Report) -> None:
        try:
            archive = zipfile.ZipFile(path)
        except (OSError, zipfile.BadZipFile) as exc:
            report.fail(str(path), f"cannot open ZIP: {exc}")
            return
        with archive:
            for info in sorted(archive.infolist(), key=lambda i: i.filename):
                if info.is_dir():
                    continue
                name = info.filename
                if not self._check_path(name, report):
                    continue
                mode = (info.external_attr >> 16) & 0o170000
                if mode == 0o120000:
                    try:
                        target = archive.read(info).decode("utf-8", "replace")
                    except (OSError, RuntimeError) as exc:
                        report.fail(_norm(name), f"cannot read ZIP symlink: {exc}")
                        continue
                    self._symlink_target_ok(name, target, report)
                    continue
                try:
                    data = archive.read(info)
                except (OSError, RuntimeError) as exc:
                    report.fail(_norm(name), f"cannot read ZIP member: {exc}")
                    continue
                self.scan_bytes(name, data, report)

    def scan_tar(self, path: Path, report: Report) -> None:
        try:
            archive = tarfile.open(path, "r:*")
        except (OSError, tarfile.TarError) as exc:
            report.fail(str(path), f"cannot open tar: {exc}")
            return
        with archive:
            for member in sorted(archive.getmembers(), key=lambda m: m.name):
                if member.issym() or member.islnk():
                    self._symlink_target_ok(member.name, member.linkname, report)
                    continue
                if not member.isfile():
                    continue
                if not self._check_path(member.name, report):
                    continue
                extracted = archive.extractfile(member)
                if extracted is None:
                    report.fail(_norm(member.name), "cannot read tar member")
                    continue
                try:
                    data = extracted.read()
                except OSError as exc:
                    report.fail(_norm(member.name), f"cannot read tar member: {exc}")
                    continue
                self.scan_bytes(member.name, data, report)


def run_gate(
    target: Path, manifest_path: Path, mode: str, extra_manifest: Path | None = None
) -> Report:
    manifest = Manifest.load(manifest_path, extra_manifest)
    scanner = Scanner(manifest, mode)
    report = Report(str(target))
    try:
        if not target.exists():
            raise ManifestError(f"target not found: {target}")
        if target.is_dir():
            scanner.scan_dir(target, report)
        elif zipfile.is_zipfile(target):
            scanner.scan_zip(target, report)
        elif tarfile.is_tarfile(target):
            scanner.scan_tar(target, report)
        else:
            raise ManifestError(f"not a directory, ZIP or tar archive: {target}")
    except OSError as exc:
        raise ManifestError(f"cannot read target: {exc}") from exc
    return report


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("target", type=Path)
    ap.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    ap.add_argument(
        "--extra-manifest",
        type=Path,
        default=None,
        help="optional additive private manifest (keep it untracked, e.g. under .agent-work)",
    )
    ap.add_argument("--mode", choices=("release", "source"), default="release")
    ap.add_argument("--json", action="store_true", help="emit a machine-readable result")
    args = ap.parse_args(argv)
    try:
        report = run_gate(args.target, args.manifest, args.mode, args.extra_manifest)
    except ManifestError as exc:
        print(f"FAIL {args.target}: {exc}", file=sys.stderr)
        return 2
    if args.json:
        print(
            json.dumps(
                {
                    "target": report.target,
                    "mode": args.mode,
                    "extra_manifest": str(args.extra_manifest) if args.extra_manifest else None,
                    "passed": not report.violations,
                    "violations": [v.__dict__ for v in report.violations],
                    "warnings": report.warnings,
                },
                indent=2,
            )
        )
    else:
        if report.violations:
            print(f"FAIL {report.target}: {len(report.violations)} violation(s)")
            for v in report.violations:
                print(f" - {v.path}: {v.reason}")
        else:
            print(f"PASS {report.target}")
        for w in report.warnings:
            print(f" warn: {w}")
    return 1 if report.violations else 0


if __name__ == "__main__":
    sys.exit(main())
