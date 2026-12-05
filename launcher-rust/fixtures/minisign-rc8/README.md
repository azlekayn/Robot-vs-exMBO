# Throwaway minisign fixtures for the updater test

These files were generated for the release-key patch with `minisign 0.11` from the
`localhost/exmbo-minisign:1` image. They are **not** the project release key and the private
halves were not committed.

- `throwaway.pub`, `other.pub`: two throwaway Ed25519 public keys.
- `dummy.bin`: the signed asset.
- `dummy.correct.minisig`: signed by `throwaway.key` for
  `file:dummy.bin version:0.8.0 channel:stable target:windows-x86_64`.
- `dummy.wrong-key.minisig`: the same asset and comment, signed by `other.key`.
- `dummy.wrong-file.minisig`: `throwaway.key`, comment names `other.zip`.
- `dummy.wrong-version.minisig`: `throwaway.key`, comment says `version:0.9.0`.
- `dummy.older.minisig`: `throwaway.key`, comment says `version:0.7.9`.

To recreate them, generate two keys with `minisign -G -W`, sign `dummy.bin` with `-S` and the
trusted comments above, and copy only the public keys, asset and `.minisig` files here.
