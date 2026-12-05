# Throwaway minisign interop fixture

These files were produced with real `minisign 0.11` in Podman using a temporary key that was
deleted immediately afterwards. They are **not** project release keys and must never be used to
sign a real release.

Generation (in a scratch directory, not the repository):

```bash
minisign -G -W -p release.pub -s release.key
printf 'interop asset for the updater signature tests\n' > asset.bin
minisign -S -s release.key -m asset.bin \
  -t 'file:asset.bin version:2.9.0-beta2 channel:beta target:windows-x86_64'
cp asset.bin.minisig asset.prehashed.minisig
minisign -S -l -s release.key -m asset.bin \
  -t 'file:asset.bin version:2.9.0-beta2 channel:beta target:windows-x86_64'
mv asset.bin.minisig asset.legacy.minisig
```

`asset.prehashed.minisig` is the default `minisign -S` output: an `ED` packet whose Ed25519
signature is over BLAKE2b-512 of `asset.bin`. `asset.legacy.minisig` is the `-l` output: an
`Ed` packet signed over the asset bytes. Both use the same public key (`release.pub`).

The secret key was deleted and is not part of the repository or this fixture.
