# CA bundle for HTTPS

`ca-bundle.crt` is the verbatim curl CA extract of the Mozilla root store. The same file ships
on Linux and Windows and is loaded next to the network module:

- Windows: `bin\gpu\ssl\cert.pem` (beside `bin\gpu\exmbonet.dll`)
- Linux: `<module dir>/ssl/cert.pem` (beside `libexmbonet.so`)

`gpu/bbnet/.../http.cpp` resolves the module directory with `GetModuleFileNameW` / `dladdr` and
passes this path to `SSL_CTX_load_verify_locations` via cpp-httplib. It never uses the
compiled-in `OPENSSLDIR` (which is `/etc/ssl` and does not exist on Windows). If the file is
missing, HTTPS verification fails closed; it is never disabled as a fallback.

## Provenance

| Field | Value |
|---|---|
| Source | <https://curl.se/ca/cacert.pem> |
| Upstream | Mozilla `certdata.txt`, <https://curl.se/docs/caextract.html> |
| Conversion | `mk-ca-bundle.pl` 1.35 |
| Mozilla data timestamp | Thu Dec 3 04:12:02 2026 GMT |
| Retrieved | 2026-12-03 |
| Certificates | 113 |
| SHA-256 of `ca-bundle.crt` | `e356a5219f234da64b8589947e3a6f1ed9fc0906358c8d354d804bf3c0ff2f12` |
| Upstream `## SHA256` header | `6d177e33ab54b338edfee24dc3868585833636716a320a725137ab4a15927292` |
| Licence | Mozilla Public License 2.0 (`https://mozilla.org/MPL/2.0/`), stated in the file header |
| Licence text | `packaging/windows/licenses/MPL-2.0.txt`; shipped as `LICENSES/MPL-2.0.txt` |

`SHA256SUMS` is checked by the Windows package and by the Linux, Deck and AppImage build/stage
scripts; all four refuse to build on a mismatch. To update: fetch a new `cacert.pem`, replace
the file, update the table and `SHA256SUMS`, and re-run the Windows package + Wine T1 gate (W7
loads a private CA through `sceHttpsLoadCert`; the bundle itself is only consulted for sessions
without a loaded CA).

## Trust boundary

The portable install directory is user-writable, so the bundle is as trusted as
`exmbonet.dll`: anyone who can replace `cert.pem` can replace the module. Extract the ZIP
under the user's profile with default ACLs, or install read-only, when several local users can
write to the install directory. `http.cpp` never falls back to the process CWD or `OPENSSLDIR`;
a missing/unreadable bundle or a module directory that cannot be resolved refuses HTTPS.

Private shadNet deployments do not need a public root in this bundle: generate a private CA and
have the title register it with `sceHttpsLoadCert`; that context then verifies against exactly
those certificates and never falls back to "verification off".
