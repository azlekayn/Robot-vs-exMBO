# Rust port of the runtime Python

`port-core` is the library, `port-run` the `exmbo-run` CLI. `run.py` prefers the CLI when
`bin/exmbo-run` (packaged) or `out/exmbo-run` (built) exists; `EXMBO_PORT_RUNNER`
points at a development binary and `EXMBO_PYTHON_RUNNER=1` forces the Python path.

## Build and test

From the repository root, with the project's pinned bookworm Rust image (host cargo cache is read
only, so nothing is installed):

```sh
export TMPDIR=$PWD/.agent-work/tmp
podman run --rm --security-opt label=disable \
  -v "$PWD:/src" -v "$HOME/.cargo:/cargo:ro" -v "$HOME/.rustup:/rustup:ro" \
  -v "$PWD/.agent-work/tmp/target:/target" -w /src \
  -e CARGO_HOME=/cargo -e RUSTUP_HOME=/rustup -e CARGO_TARGET_DIR=/target \
  -e CARGO_NET_OFFLINE=true -e TMPDIR=/tmp/cargo-test \
  docker.io/library/rust:1-bookworm cargo test --workspace
```

The real-dump tests are skipped when the dump is absent. To run them in the container, mount the
dump read only and point the variables at it:

```sh
podman run ... -v /path/to/extracted:/dump:ro \
  -e EXMBO_GAME_DIR=/dump/CUSA18758 -e EXMBO_PATCH_DIR=/dump/CUSA18758-UPDATE ...
```

`PORT_UPDATE_GOLDEN=1` records `crates/port-run/tests/equivalence/golden/<step>.json` from the
Python run; the same test always checks the Python run against it too, so a hash is never edited to
make the port pass.

## Adding a step

1. `crates/port-core/src/steps/<name>.rs`: `pub const STEP`, `pub fn run(&[OsString])`, `pub fn usage()`.
2. Register it in `crates/port-core/src/steps/mod.rs` (phase 2 has its own marked block).
3. Add a case in `crates/port-run/tests/equivalence_<name>.rs`; both commands share cwd and absolute
   arguments, and the harness compares exit status, output text, file set, SHA-256 and modes.
4. Add the wrapper to `scripts/port_api.py` (or `RUST_SCRIPT_STEPS` for subprocess-style scripts).

Environment names live only in `port-core/src/env.rs` (and the named constants in `port_api.py`);
the internal rename touches those two files.
