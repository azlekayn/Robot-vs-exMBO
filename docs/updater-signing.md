# Signing executable updates

The updater verifies a detached minisign/Ed25519 signature beside a release asset before it
opens or extracts it. The public release key is pinned in `launcher-rust/src/core/update.rs`
with id **`B761E56B57C14F25`**. The private half stays offline and is used only at release time.

A published `.sha256` is still fetched and checked; it is corruption integrity, not
authenticity. The signature is the authenticity check. Both are required.

## Key custody

The private key (`release.key`) never enters the repository, a container image, a build log or
a chat. Keep it offline or in a hardware-backed environment, back it up according to your own
policy, and pass its folder to the signing container as a read-only mount. The path below is a
placeholder:

```sh
export KEY_DIR=/path/to/offline/keys     # contains release.key, never the repo
```

## Sign a release

Use the pinned minisign 0.11 image so the packet format matches what the updater verifies:

```sh
podman run --rm \
  -v "$PWD:/work:Z" -v "$KEY_DIR:/keys:ro" -w /work \
  localhost/exmbo-minisign:1 bash -lc '
    minisign -S -s /keys/release.key -m Robot-vs-exMBO-windows.zip \
      -t "file:Robot-vs-exMBO-windows.zip version:0.8.0 channel:stable target:windows-x86_64"
    minisign -S -l -s /keys/release.key -m Robot-vs-exMBO-x86_64.AppImage \
      -t "file:Robot-vs-exMBO-x86_64.AppImage version:0.8.0 channel:stable target:linux-x86_64"
  '
```

`minisign -S` writes an `ED` packet (Ed25519 over BLAKE2b-512 of the asset); the updater
streams that hash. The legacy `-l` form (`Ed`, Ed25519 over the asset bytes) is also accepted.
`-x <file>` writes the signature somewhere other than `<asset>.minisig`; keep the default so
the updater finds it.

The trusted comment is **required** and structured. It must name the exact asset file name, the
**full release version** (the tag after the system/`v` prefix, including any pre-release suffix
such as `-beta2`), the channel (`stable` or `beta`) and the target. Other `key:value` tokens
(for example minisign's `timestamp:`) are allowed, but values must not contain whitespace.
Without `-t`, minisign's default `timestamp:... file:...` comment does not bind a version,
channel or target and is refused.

The accepted targets are `windows-x86_64` and `linux-x86_64`. The channel must match the
release: a stable feed entry cannot install an asset signed with `channel:beta`.

Publish the asset, its `.sha256` and its `.minisig` beside each other. The updater fetches
`<asset>.sha256` and `<asset>.minisig` from the same trusted host.

The updater looks an asset up by **suffix** (`.appimage` on Linux, `.zip` on Windows), not by an
exact name, and takes the first asset in the release that matches: renaming the AppImage does not
strand an installed copy, and two names may be published side by side during a transition (the
first one listed wins). From rc13 the AppImage is
`Robot-vs-exMBO-x86_64.AppImage` (the old `Robot-vs-exMBO-linux-x86_64.AppImage` was an AppImage
catalog naming warning: every AppImage is Linux). Both are accepted, and both may be published
side by side during a transition; the trusted comment and the `.sha256` still bind each file by
its exact name.

## The pinned public key

`TRUSTED_RELEASE_KEYS` in `launcher-rust/src/core/update.rs` currently holds:

```rust
pub const TRUSTED_RELEASE_KEYS: &[ReleasePublicKey] = &[ReleasePublicKey {
    id: [0x25, 0x4f, 0xc1, 0x57, 0x6b, 0xe5, 0x61, 0xb7],
    key: [
        0x44, 0x2c, 0xa2, 0x29, 0x93, 0x79, 0x0c, 0xf3, 0x58, 0xf3, 0xdd, 0x5a, 0x19, 0x60,
        0x12, 0x22, 0x53, 0x01, 0x08, 0x95, 0x54, 0xc9, 0x8f, 0xf7, 0x94, 0x9d, 0xfb, 0xd3,
        0x78, 0x53, 0x5c, 0x97,
    ],
}];
```

The key id in a release signature must match a pinned id; an unknown key is refused. The
8-byte id is the little-endian form of the printed key id (`B761E56B57C14F25`).

To rotate, generate the new key offline, add its public half to the list before signing with
it, keep the old key until the old releases are no longer offered, and remove the old key only
after its releases are withdrawn.

The public-key file's second line is base64. Decode it and print the Rust arrays:

```sh
python3 - <<'PY'
import base64
packet = base64.b64decode(open('release.pub', encoding='utf-8').read().splitlines()[1])
assert len(packet) == 42 and packet[:2] == b'Ed', packet[:2]
print('id  = [%s]' % ', '.join(f'0x{b:02x}' for b in packet[2:10]))
print('key = [%s]' % ', '.join(f'0x{b:02x}' for b in packet[10:42]))
PY
```

`parse_release_public_key()` accepts the same public-key file in tests/tools and returns this
struct.

## What the updater does

1. It requires a pinned key (`executable_updates_trusted()` is true with the key above).
2. It downloads the asset and its `.sha256`, then checks the checksum.
3. It downloads the `.minisig`, parses the `ED` or `Ed` packet, matches the key id and verifies
   the Ed25519 signature with `ring`: over BLAKE2b-512 of the asset for `ED`, over the asset
   bytes for `Ed`. It also verifies minisign's global signature over the primary signature plus
   the exact trusted comment. `ED` hashes the file in bounded chunks from the same open handle.
4. It parses the trusted comment and requires `file:`, `version:`, `channel:` and `target:` to
   equal the asset URL's file name, the release's full version and channel, and this platform.
   The comparison is semver-style: `2.9.0-beta1 < 2.9.0-beta2 < 2.9.0`; equal versions are
   refused, not reinstalled.
5. Only then does it open/extract the Windows ZIP or rename the AppImage, from the same open
   file handle that was read for verification (there is no path reopen in between).

A missing, malformed, unknown-key or mismatching signature, a comment for another
file/channel/version/target, a malformed or empty version, or a rollback aborts before
extraction or rename.

Only the existing local-only per-invocation opt-in `EXMBO_ALLOW_LOCAL_INSTALL=1` (the same
exact-`1` switch `--install-update` uses) allows an older signed version. The release feed cannot
set the process environment, so a feed can never enable a downgrade.

## Tests

`launcher-rust/fixtures/minisign-rc8/` holds a throwaway key pair's **public** keys, a dummy
asset and real minisign 0.11 signatures: correct, wrong key, wrong file, wrong comment and an
older version. The Rust tests inject those public keys into
`verify_release_signature(..., keys, ...)`, so the pinned production key is never used as a
test fixture. The private halves were not committed.
