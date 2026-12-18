#!/usr/bin/env python3
"""Verified-index helper for the local .deb transport store.

The store's manifest is derived from the snapshot's Packages indices, whose SHA-256 is pinned
in upstream-lock.sh (and whose InRelease files were OpenPGP-checked). It is never derived from
a .deb file's own headers: a .deb is accepted only when its SHA-256 is listed by a verified
index, and the name/version/architecture are taken from that index stanza.

Commands:
  validate --indices DIR --manifest FILE [--required CONTAINERFILE]
  capture  --indices DIR --debs DIR --out FILE

Exit 0 on success; exit 1 with a diagnostic on any inconsistency.
"""
import argparse
import hashlib
import lzma
import os
import re
import sys
from urllib.parse import unquote

FIELD_RE = re.compile(r"^([A-Za-z0-9-]+):\s*(.*)$")
SHA_RE = re.compile(r"^[0-9a-f]{64}$")
DEB_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9.+:~%_-]*\.deb$")
ARG_RE = re.compile(r"^ARG\s+([A-Za-z_][A-Za-z0-9_]*)=(\S+)\s*$", re.M)
SPEC_RE = re.compile(r"(?<![\w.-])([a-z0-9][a-z0-9+.-]*)=([^\s\\;]+)")
VAR_RE = re.compile(r"\$\{([A-Za-z_][A-Za-z0-9_]*)\}|\$([A-Za-z_][A-Za-z0-9_]*)")


def fail(message):
    print(f"deb store: {message}", file=sys.stderr)
    raise SystemExit(1)


def read_stanzas(path):
    opener = lzma.open if path.endswith(".xz") else open
    try:
        with opener(path, "rt", encoding="utf-8", errors="replace") as handle:
            stanza = {}
            for line in handle:
                line = line.rstrip("\n")
                if not line.strip():
                    if stanza:
                        yield stanza
                    stanza = {}
                    continue
                match = FIELD_RE.match(line)
                if match and not line.startswith(" "):
                    stanza[match.group(1)] = match.group(2).strip()
            if stanza:
                yield stanza
    except (OSError, lzma.LZMAError) as exc:
        fail(f"cannot read index {path}: {exc}")


def load_indices(directory, suites, components, with_files=False):
    """Map SHA-256 -> (package, version, architecture, suite, component).

    Only the exact `$suite.$component.Packages.xz` set for the pinned suites/components is
    trusted. Any other `*.Packages*` file is rejected: an unpinned index must never be able
    to authorize a .deb.
    """
    index = {}
    files = {}
    if not os.path.isdir(directory):
        fail(f"indices directory {directory} is missing")
    expected = {
        f"{suite}.{component}.Packages.xz"
        for suite in suites
        for component in components
    }
    present = set()
    for name in os.listdir(directory):
        if ".Packages" not in name:
            continue
        if name not in expected:
            fail(f"unexpected index file {name} (only the pinned Packages.xz set is trusted)")
        present.add(name)
    missing = sorted(expected - present)
    if missing:
        fail("missing verified index file(s): " + ", ".join(missing))
    for name in sorted(expected):
        path = os.path.join(directory, name)
        if os.path.islink(path) or not os.path.isfile(path):
            fail(f"{name}: index entry is not a regular file")
        stem = name[: -len(".xz")]
        suite, component = stem.split(".")[0], stem.split(".")[1]
        for stanza in read_stanzas(path):
            sha = stanza.get("SHA256", "")
            package = stanza.get("Package", "")
            version = stanza.get("Version", "")
            arch = stanza.get("Architecture", "")
            if sha and package and version and arch and SHA_RE.match(sha):
                index.setdefault(sha, (package, version, arch, suite, component))
                if with_files:
                    filename = stanza.get("Filename", "")
                    size = stanza.get("Size", "")
                    if filename:
                        files.setdefault(
                            filename,
                            (sha, package, version, arch, suite, component, size),
                        )
    if not index:
        fail(f"no Packages stanzas found in {directory}")
    if with_files:
        return index, files
    return index


def read_manifest(path):
    rows = []
    try:
        handle = open(path, "r", encoding="utf-8")
    except OSError as exc:
        fail(f"cannot read manifest {path}: {exc}")
    with handle:
        for number, line in enumerate(handle, 1):
            line = line.rstrip("\n")
            if not line:
                continue
            fields = line.split("\t")
            if len(fields) != 7:
                fail(f"{path}:{number}: expected 7 tab-separated fields, got {len(fields)}")
            sha, package, version, arch, suite, component, filename = fields
            if not SHA_RE.match(sha):
                fail(f"{path}:{number}: invalid SHA-256")
            if not package or not version or not arch or not suite or not component:
                fail(f"{path}:{number}: empty package identity field")
            if not DEB_RE.match(filename):
                fail(f"{path}:{number}: unsafe file name {filename!r}")
            rows.append((sha, package, version, arch, suite, component, filename))
    if not rows:
        fail(f"{path}: manifest is empty")
    return rows


def required_specs(path):
    """Yield (package, version) for every pinned apt spec in a Containerfile."""
    try:
        text = open(path, "r", encoding="utf-8").read()
    except OSError as exc:
        fail(f"cannot read {path}: {exc}")
    args = dict(ARG_RE.findall(text))
    # Only RUN bodies can carry apt specs; LABEL/ENV lines like org.exmbo.portable="1" are not
    # packages.
    scan = "\n".join(
        line for line in text.splitlines()
        if not re.match(r"^\s*(#|LABEL|ENV|ARG)\b", line)
    )

    def expand(value):
        return VAR_RE.sub(lambda m: args.get(m.group(1) or m.group(2), m.group(0)), value)

    for match in SPEC_RE.finditer(scan):
        package, version = match.group(1), expand(match.group(2)).strip("\"'")
        if "$" in version or not re.match(r"^[0-9]", version):
            continue
        yield package, version


def split_list(value):
    return [item for item in value.split() if item]


def command_validate(args):
    suites = split_list(args.suites)
    components = split_list(args.components)
    index = load_indices(args.indices, suites, components)
    rows = read_manifest(args.manifest)
    seen_files = set()
    seen_shas = set()
    have = {}
    for sha, package, version, arch, suite, component, filename in rows:
        if filename in seen_files:
            fail(f"duplicate manifest file {filename}")
        if sha in seen_shas:
            fail(f"duplicate manifest SHA-256 {sha}")
        seen_files.add(filename)
        seen_shas.add(sha)
        entry = index.get(sha)
        if entry is None:
            fail(f"{filename}: SHA-256 {sha} is not listed by the verified indices")
        if entry[:3] != (package, version, arch):
            fail(
                f"{filename}: manifest says {package}={version}/{arch}, "
                f"verified indices say {entry[0]}={entry[1]}/{entry[2]}"
            )
        # The same bytes can be listed under several suites/components (and even different
        # pool paths after a component move). Suite/component is provenance, not identity:
        # require a pinned value, but do not force the first-seen index row.
        if suite not in suites or component not in components:
            fail(f"{filename}: manifest suite/component {suite}/{component} is not a pinned index")
        have[package] = version
    if args.required:
        missing = []
        for package, version in required_specs(args.required):
            got = have.get(package)
            if got != version:
                missing.append(f"{package}={version} (store has {got or 'none'})")
        if missing:
            fail("package store does not satisfy the Containerfile: " + ", ".join(sorted(missing)))
    print(f"deb store: {len(rows)} packages match the verified indices")


def command_capture(args):
    index = load_indices(args.indices, split_list(args.suites), split_list(args.components))
    bootstrap = set(split_list(args.bootstrap))
    if not os.path.isdir(args.debs):
        fail(f"deb directory {args.debs} is missing")
    lines = []
    seen_shas = {}
    seen_names = set()
    for name in sorted(os.listdir(args.debs)):
        if not name.endswith(".deb"):
            continue
        path = os.path.join(args.debs, name)
        if os.path.islink(path) or not os.path.isfile(path):
            fail(f"{name}: not a regular file")
        if not DEB_RE.match(name):
            fail(f"{name}: unsafe file name")
        if name in seen_names:
            fail(f"{name}: duplicate file name")
        seen_names.add(name)
        digest = hashlib.sha256()
        with open(path, "rb") as handle:
            for chunk in iter(lambda: handle.read(1024 * 1024), b""):
                digest.update(chunk)
        sha = digest.hexdigest()
        entry = index.get(sha)
        if entry is None:
            package = name.split("_", 1)[0]
            if package in bootstrap:
                # The CA bootstrap intentionally uses the signed live archive; if it differs
                # from the snapshot pin, its bytes are not index-listed and must not be stored.
                print(f"deb store: excluding live-bootstrap {name}", file=sys.stderr)
                continue
            fail(f"{name}: SHA-256 {sha} is not listed by the verified indices")
        if sha in seen_shas:
            fail(f"{name}: same bytes as {seen_shas[sha]} (duplicate package)")
        seen_shas[sha] = name
        package, version, arch, suite, component = entry
        lines.append("\t".join([sha, package, version, arch, suite, component, name]))
    if not lines:
        fail("no .deb files found to capture")
    with open(args.out, "w", encoding="utf-8") as handle:
        for line in sorted(lines):
            handle.write(line + "\n")
    print(f"deb store: captured {len(lines)} packages")


def command_specs(args):
    seen = set()
    for package, version in required_specs(args.required):
        spec = f"{package}={version}"
        if spec not in seen:
            seen.add(spec)
            print(spec)


def command_plan(args):
    _, files = load_indices(
        args.indices,
        split_list(args.suites),
        split_list(args.components),
        with_files=True,
    )
    paths = []
    try:
        handle = open(args.uris, "r", encoding="utf-8")
    except OSError as exc:
        fail(f"cannot read URI list {args.uris}: {exc}")
    with handle:
        for number, line in enumerate(handle, 1):
            line = line.strip()
            if not line:
                continue
            if line.startswith("'"):
                quote = line.find("'", 1)
                if quote < 0:
                    fail(f"{args.uris}:{number}: malformed URI line")
                uri = line[1:quote]
                marker = uri.find("/repo/")
                if marker >= 0:
                    path = uri[marker + len("/repo/"):]
                else:
                    path = uri.rsplit("/", 1)[-1]
                # apt percent-encodes e.g. `+` as %2b in the URI; index Filename fields use
                # the literal bytes.
                path = unquote(path)
            else:
                path = unquote(line)
            paths.append(path)
    rows = []
    for path in sorted(set(paths)):
        entry = files.get(path)
        if entry is None:
            fail(f"resolved package {path} is not listed by the verified indices")
        sha, package, version, arch, suite, component, size = entry
        if not size.isdigit() or int(size) <= 0:
            fail(f"{path}: verified index has no usable Size")
        filename = path.rsplit("/", 1)[-1]
        if not DEB_RE.match(filename):
            fail(f"{path}: unsafe package file name")
        rows.append((sha, package, version, arch, suite, component, filename, path, size))
    if not rows:
        fail("no resolved packages to plan")
    # The plan is written by the host after running a container over a read-only mount. Create
    # it exclusively and without following symlinks so a planted path cannot redirect the write.
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL
    if hasattr(os, "O_NOFOLLOW"):
        flags |= os.O_NOFOLLOW
    try:
        descriptor = os.open(args.out, flags, 0o600)
    except OSError as exc:
        fail(f"cannot create plan {args.out}: {exc}")
    with os.fdopen(descriptor, "w", encoding="utf-8") as handle:
        for row in rows:
            handle.write("\t".join(row) + "\n")
    print(f"deb store: planned {len(rows)} verified packages")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    validate = sub.add_parser("validate")
    validate.add_argument("--indices", required=True)
    validate.add_argument("--manifest", required=True)
    validate.add_argument("--required")
    validate.add_argument("--suites", required=True)
    validate.add_argument("--components", required=True)
    validate.set_defaults(func=command_validate)
    capture = sub.add_parser("capture")
    capture.add_argument("--indices", required=True)
    capture.add_argument("--debs", required=True)
    capture.add_argument("--out", required=True)
    capture.add_argument("--suites", required=True)
    capture.add_argument("--components", required=True)
    capture.add_argument("--bootstrap", default="")
    capture.set_defaults(func=command_capture)
    specs = sub.add_parser("specs")
    specs.add_argument("--required", required=True)
    specs.set_defaults(func=command_specs)
    plan = sub.add_parser("plan")
    plan.add_argument("--indices", required=True)
    plan.add_argument("--suites", required=True)
    plan.add_argument("--components", required=True)
    plan.add_argument("--uris", required=True)
    plan.add_argument("--out", required=True)
    plan.set_defaults(func=command_plan)
    args = parser.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
