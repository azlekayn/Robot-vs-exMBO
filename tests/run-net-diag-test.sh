#!/usr/bin/env bash
# Privacy and bounded-queue regression test for the Phase 0/1 diagnostics writer.
#
# Usage: tests/run-net-diag-test.sh /path/to/net-diag-test
#
# Uses only a project-local TMPDIR; never starts the game and never reads user saves.
set -euo pipefail

bin=$(readlink -f -- "${1:?usage: run-net-diag-test.sh <net-diag-test binary>}")
repo=$(cd -- "$(dirname -- "$0")/.." && pwd)
tmp_root=${TMPDIR:-$repo/.build/tmp}
mkdir -p "$tmp_root"
work=$(mktemp -d "$tmp_root/net-diag-test.XXXXXX")

# A failing gate log must name the reason. Every binary invocation redirects its output to a
# per-mode file (the writer's own reason is a "net-diag-test: ..." line) and the trap below
# deletes the directory, so a bare `set -e` exit used to leave only the "work: ..." line and
# cost a whole gate run. ERR names the exact command; the reason lines are copied out before
# the cleanup removes the files.
on_error() {
    local rc=$?
    echo "net-diag-test: FAILED (exit $rc) at: $BASH_COMMAND" >&2
    local f
    for f in "$work"/*.out; do
        if [ -f "$f" ] && grep -q '^net-diag-test:' "$f" 2>/dev/null; then
            grep -H '^net-diag-test:' "$f" 2>/dev/null | sed 's/^/    /' >&2 || true
        fi
    done
    return 0
}
trap on_error ERR
trap 'rm -rf "$work"' EXIT

echo "work: $work"

# Two independent on-sessions. Same inputs, different random salt/session id.
for run in one two; do
    mkdir -p "$work/$run"
    # An existing user directory must not be chmod'd by the writer.
    chmod 0755 "$work/$run"
    EXMBO_NET_DIAGNOSTICS=1 EXMBO_USER_DIR="$work/$run" \
        TMPDIR="$tmp_root" "$bin" > "$work/$run.out" 2>&1
    test -s "$work/$run.out"
    j=$(find "$work/$run/net-diag" -name '*.jsonl' -print -quit)
    test -n "$j"
    cp "$j" "$work/$run.jsonl"
    # The session header names how the file is protected. POSIX verifies 0600/0700, so the
    # marker is "owner"; the reduced "volume" marker is the Windows no-ACL-volume case.
    head -1 "$work/$run.jsonl" | grep -q '"acl":"owner"'
done

# A net-diag leaf that is a symlink is refused by name, and nothing is written through it
# (the reduced mode is only for a no-ACL volume, never for a link). Its own names: the rollback
# checks below reuse `$work/refuse`.
mkdir -p "$work/refused-leaf" "$work/refused-target"
ln -s "$work/refused-target" "$work/refused-leaf/net-diag"
EXMBO_NET_DIAGNOSTICS=1 EXMBO_USER_DIR="$work/refused-leaf" TMPDIR="$tmp_root" \
    "$bin" --refused-dir > "$work/refused-leaf.out" 2>&1
grep -q '^refused-dir-ok$' "$work/refused-leaf.out"
grep -q 'session directory refused (symlink)' "$work/refused-leaf.out"
test -z "$(find "$work/refused-target" -name '*.jsonl' -print -quit)"

# A refusal line must never print a success token (R3/R2 Med): an unset/"ok"/"owner"/"volume"
# reason maps to a refusal token; real refusal tokens pass through unchanged.
"$bin" --refusal-token > "$work/refusal-token.out" 2>&1
grep -q '^refusal-token-ok$' "$work/refusal-token.out"

# Off path: calling every API must do no alias/format/queue/write work.
mkdir -p "$work/off"
chmod 0755 "$work/off"
env -u EXMBO_NET_DIAGNOSTICS EXMBO_USER_DIR="$work/off" TMPDIR="$tmp_root" \
    "$bin" --off-check > "$work/off.out" 2>&1
grep -q '^off-check-ok$' "$work/off.out"
test ! -e "$work/off/net-diag"

# Retention: more than eight sessions must leave the newest eight and no unbounded tail.
mkdir -p "$work/retain"
chmod 0755 "$work/retain"
for _ in $(seq 1 10); do
    EXMBO_NET_DIAGNOSTICS=1 EXMBO_USER_DIR="$work/retain" \
        TMPDIR="$tmp_root" "$bin" > /dev/null 2>&1
done
retained=$(find "$work/retain/net-diag" -name '*.jsonl' -type f | wc -l)
test "$retained" -le 8
test "$retained" -ge 1

# Bounded queue: a 1-byte bound forces drops; the producer must count and continue.
mkdir -p "$work/sat"
chmod 0755 "$work/sat"
EXMBO_NET_DIAGNOSTICS=1 EXMBO_USER_DIR="$work/sat" TMPDIR="$tmp_root" \
    "$bin" --saturate > "$work/sat.out" 2>&1
grep -q '^saturation-ok$' "$work/sat.out"
grep -Eq 'dropped=[1-9][0-9]*' "$work/sat.out"
sat_jsonl=$(find "$work/sat/net-diag" -name '*.jsonl' -print -quit)
test -n "$sat_jsonl"

# Per-session byte cap: the reviewer's 62 MB probe must stop at 20 MB, leave one capped record
# and still end with session_end.
mkdir -p "$work/cap"
chmod 0755 "$work/cap"
EXMBO_NET_DIAGNOSTICS=1 EXMBO_USER_DIR="$work/cap" TMPDIR="$tmp_root" \
    "$bin" --cap > "$work/cap.out" 2>&1
grep -q '^cap-ok ' "$work/cap.out"
grep -Eq 'capped=1 ended=1' "$work/cap.out"
cap_jsonl=$(find "$work/cap/net-diag" -name '*.jsonl' -print -quit)
test -n "$cap_jsonl"

# Phase 2 input records: encoding, game-vport ages, and the privacy canary (no payload).
mkdir -p "$work/input"
chmod 0755 "$work/input"
EXMBO_NET_DIAGNOSTICS=1 EXMBO_USER_DIR="$work/input" TMPDIR="$tmp_root" \
    "$bin" --input-records > "$work/input.out" 2>&1
grep -q '^input-records-ok$' "$work/input.out"

# A signature mismatch must install no hooks and write exactly one refusal record.
mkdir -p "$work/refuse"
chmod 0755 "$work/refuse"
EXMBO_NET_DIAGNOSTICS=1 EXMBO_USER_DIR="$work/refuse" TMPDIR="$tmp_root" \
    "$bin" --rollback-refuse > "$work/refuse.out" 2>&1
grep -q '^rollback-refuse-ok$' "$work/refuse.out"

# Shipped rollback coverage: unknown title and bad vtable refuse, a synthetic positive install
# and restore, and two local players with the same serial must produce two records while a
# sentinel input block never appears in the file.
for mode in rollback-title-refuse rollback-vtable-refuse rollback-positive rollback-2p boot-linked-layout; do
    mkdir -p "$work/$mode"
    chmod 0755 "$work/$mode"
    EXMBO_NET_DIAGNOSTICS=1 EXMBO_USER_DIR="$work/$mode" TMPDIR="$tmp_root" \
        "$bin" "--$mode" > "$work/$mode.out" 2>&1
    grep -q "^$mode-ok\$" "$work/$mode.out"
done

# Hook-path checks: Execute/Update values reach the frame, a constant consumed serial is a
# stall, a one-player menu object is not recorded before a match, a one-local-player match
# object is recorded, the 1 pps peer cannot open a battle, an idle match gap closes/opens, the
# last established-peer teardown flushes immediately, and the D baseline/recv-gap/serial
# triggers fire once per real incident while constant D=4 stays calm. A 4P interleaved gap
# must stay armed only for the player that is actually in the gap.
for mode in hook-execute-update hook-unknown-recv hook-recv-site hook-recv-site-fail hook-serial-stall hook-dedup-tick hook-menu-gate hook-single-local battle-peer-rate battle-established-peer battle-observed-endpoint battle-teardown-end battle-teardown-delayed-writer input-two-battles input-trigger-calibration input-recv-gap-4p; do
    mkdir -p "$work/$mode"
    chmod 0755 "$work/$mode"
    EXMBO_NET_DIAGNOSTICS=1 EXMBO_USER_DIR="$work/$mode" TMPDIR="$tmp_root" \
        "$bin" "--$mode" > "$work/$mode.out" 2>&1
    grep -q "^$mode-ok" "$work/$mode.out"
done

# R3 N1: the recorded real online call pattern (Execute and both slot hooks fire, Update never
# does) must still sample the desync check at its cadence.
mkdir -p "$work/desync-hooks"
chmod 0755 "$work/desync-hooks"
EXMBO_NET_DIAGNOSTICS=1 EXMBO_DESYNC_CHECK=1 EXMBO_USER_DIR="$work/desync-hooks" \
    TMPDIR="$tmp_root" "$bin" --desync-hooks > "$work/desync-hooks.out" 2>&1
grep -q "^desync-hooks-ok" "$work/desync-hooks.out"

# A written row is readable before the 1 Hz tick, the 4 KiB stdio overflow or shutdown (the
# pre-fix writer cleared its batch before testing it for a flush and held rows for ~1 s).
mkdir -p "$work/flush-visible"
chmod 0755 "$work/flush-visible"
EXMBO_NET_DIAGNOSTICS=1 EXMBO_USER_DIR="$work/flush-visible" TMPDIR="$tmp_root" \
    "$bin" --writer-flush-visible > "$work/flush-visible.out" 2>&1
grep -q '^writer-flush-visible-ok visible_ms=[0-9]' "$work/flush-visible.out"

# Split/route rows through the real writer: the transport's field builder and peer_event must
# write readable rows carrying the battle frame and salted aliases only, never the endpoint.
mkdir -p "$work/split-rows"
chmod 0755 "$work/split-rows"
EXMBO_NET_DIAGNOSTICS=1 EXMBO_USER_DIR="$work/split-rows" TMPDIR="$tmp_root" \
    "$bin" --split-rows > "$work/split-rows.out" 2>&1
grep -q "^split-rows-ok" "$work/split-rows.out"

# The lock-free input ring under an 8-thread burst: bounded, exact drop accounting, no
# malformed lines, and input counters in session_end.
mkdir -p "$work/ring"
chmod 0755 "$work/ring"
EXMBO_NET_DIAGNOSTICS=1 EXMBO_USER_DIR="$work/ring" TMPDIR="$tmp_root" \
    "$bin" --input-ring-stress > "$work/ring.out" 2>&1
grep -q '^input-ring-stress-ok$' "$work/ring.out"

# A serial stall is an in-band input/stall capture, not the battle end: constant serials for
# 240 frames write one input/stall and leave input/battle_end for the real end.
mkdir -p "$work/end"
chmod 0755 "$work/end"
EXMBO_NET_DIAGNOSTICS=1 EXMBO_USER_DIR="$work/end" TMPDIR="$tmp_root" \
    "$bin" --input-battle-end > "$work/end.out" 2>&1
grep -q '^input-battle-end-ok' "$work/end.out"

# Writer stall + full mailbox: peer_sample must stay under 1 ms while the writer is asleep,
# count a dropped control, and shutdown must interrupt the 20 s stall promptly.
mkdir -p "$work/stall"
chmod 0755 "$work/stall"
EXMBO_NET_DIAGNOSTICS=1 EXMBO_USER_DIR="$work/stall" TMPDIR="$tmp_root" \
    "$bin" --writer-stall > "$work/stall.out" 2>&1
grep -q '^writer-stall-ok max_us=.* dropped=[1-9][0-9]* shutdown_ms=.*' "$work/stall.out"

# Stall recovery: after the stall capture, recovered frames must be flushed by the real
# session_end battle end (one input/stall plus one input/battle_end).
mkdir -p "$work/recovery"
chmod 0755 "$work/recovery"
EXMBO_NET_DIAGNOSTICS=1 EXMBO_USER_DIR="$work/recovery" TMPDIR="$tmp_root" \
    "$bin" --input-stall-recovery > "$work/recovery.out" 2>&1
grep -q '^input-stall-recovery-ok' "$work/recovery.out"

# The rolling one-hour capture budget must stop a second eligible trigger without touching
# the per-session cap.
mkdir -p "$work/hour"
chmod 0755 "$work/hour"
EXMBO_NET_DIAGNOSTICS=1 EXMBO_USER_DIR="$work/hour" TMPDIR="$tmp_root"     "$bin" --input-capture-hour-cap > "$work/hour.out" 2>&1
grep -q '^input-capture-hour-cap-ok' "$work/hour.out"

# Flight recorder: the first 5 s of a battle is always full detail, then 1 s snippets are
# scattered at random 40-60 s gaps. The same seed must reproduce the same relative snippet
# starts; a different seed must not. The laggy stream exercises trigger + cooldown.
run_flight() {
    local name=$1 seed=$2 laggy=$3
    mkdir -p "$work/$name"
    chmod 0755 "$work/$name"
    if [ "$laggy" = 1 ]; then
        EXMBO_NET_DIAGNOSTICS=1 EXMBO_TEST_SEED="$seed" EXMBO_TEST_LAGGY=1 \
            EXMBO_USER_DIR="$work/$name" TMPDIR="$tmp_root" \
            "$bin" --input-flight > "$work/$name.out" 2>&1
    else
        EXMBO_NET_DIAGNOSTICS=1 EXMBO_TEST_SEED="$seed" EXMBO_USER_DIR="$work/$name" \
            TMPDIR="$tmp_root" "$bin" --input-flight > "$work/$name.out" 2>&1
    fi
    grep -q '^input-flight-ok' "$work/$name.out"
}
run_flight flight-a 111 0
run_flight flight-b 111 0
run_flight flight-c 222 0
run_flight flight-laggy 333 1
if ! cmp -s <(grep '^baseline-starts=' "$work/flight-a.out") \
            <(grep '^baseline-starts=' "$work/flight-b.out"); then
    echo "flight: the same seed produced different snippet starts" >&2
    exit 1
fi
if cmp -s <(grep '^baseline-starts=' "$work/flight-a.out") \
          <(grep '^baseline-starts=' "$work/flight-c.out"); then
    echo "flight: a different seed produced identical snippet starts" >&2
    exit 1
fi
grep -q 'laggy=1' "$work/flight-laggy.out"
grep -Eq 'captures=[1-9]' "$work/flight-laggy.out"
grep -Eq 'suppressed=[1-9]' "$work/flight-laggy.out"

python3 - "$work/one.jsonl" "$work/two.jsonl" "$work/one/net-diag" "$work/two/net-diag" \
    "$sat_jsonl" "$work/one" "$work/two" "$work/off" "$work/sat" "$bin" \
    "$work/refuse" "$work/rollback-title-refuse" "$work/rollback-vtable-refuse" \
    "$work/rollback-positive" "$work/rollback-2p" "$work/ring" "$work/flight-a" \
    "$work/end" "$work/recovery" <<'PY'
import hashlib
import json
import os
import stat
import sys

(one_path, two_path, one_dir, two_dir, sat_path,
 one_user, two_user, off_user, sat_user, bin_path,
 refuse_dir, title_dir, vtable_dir, positive_dir, twop_dir, ring_dir,
 flight_dir, end_dir, recovery_dir) = sys.argv[1:20]

def records(path):
    out = []
    with open(path, encoding="utf-8") as f:
        for line in f:
            if line.strip():
                out.append(json.loads(line))
    return out

def session(recs):
    return next(r for r in recs if r.get("type") == "session")

def event(recs, name):
    return next(r for r in recs if r.get("type") == "event" and r.get("name") == name)

def session_end(recs):
    return next(r for r in recs if r.get("type") == "session_end")

def check_accounting(label, recs):
    end = session_end(recs)
    data = [r for r in recs if r.get("type") not in ("session", "session_end")]
    assert recs[0].get("type") == "session", f"{label}: session must be first"
    assert recs[-1].get("type") == "session_end", f"{label}: session_end must be last"
    assert end.get("records_written") == len(data), (
        f"{label}: records_written={end.get('records_written')} actual={len(data)}"
    )
    assert end.get("lines_written") == 1 + len(data), (
        f"{label}: lines_written={end.get('lines_written')} actual={1 + len(data)}"
    )
    assert len(recs) == end.get("lines_written") + 1, (
        f"{label}: file lines={len(recs)} accounting={end.get('lines_written')}+1"
    )
    assert end.get("final_record_included") is False, f"{label}: final record semantics missing"
    assert end.get("write_failures") == 0, f"{label}: write_failures={end.get('write_failures')}"
    assert end.get("lines_dropped") == (
        end.get("queue_overflow_dropped", 0) + end.get("late_rejected", 0) +
        end.get("write_failures", 0) + end.get("cap_dropped", 0)
    ), f"{label}: drop components do not add up"
    assert end.get("queue_high_water", 0) <= end.get("queue_limit_lines", 0), (
        f"{label}: queue high-water exceeds the line limit"
    )
    return end

one = records(one_path)
two = records(two_path)
sat = records(sat_path)
s1 = session(one)["session"]
s2 = session(two)["session"]
c1 = event(one, "context_started")["context"]
c2 = event(two, "context_started")["context"]
p1 = event(one, "p2p_established")["peer"]
p2 = event(two, "p2p_established")["peer"]

assert len(s1) == 32 and len(s2) == 32, "session id must be 128-bit hex"
assert s1 != s2, "session ids must be independent across runs"
assert c1 != c2, "ctx=1 alias must use an independent random salt"
assert p1 != p2, "peer alias must use an independent random salt"
assert "salt" not in open(one_path, encoding="utf-8").read().lower(), "salt must never be written"

# Try to reproduce the aliases from the file alone, using the session id as the salt:
# the old format (decimal u64 salt) and the new byte-salt format, plus endian variants.
def old_alias(session_hex, kind, value):
    salt = int(session_hex, 16)
    return hashlib.sha256(f"{salt}|{kind}|{value}".encode()).hexdigest()[:16]

def new_alias(session_hex, kind, value):
    raw = bytes.fromhex(session_hex)
    seed = raw + b"|" + kind.encode() + b"|" + value.to_bytes(8, "little")
    return hashlib.sha256(seed).hexdigest()[:16]

assert old_alias(s1, "ctx", 1) != c1
assert new_alias(s1, "ctx", 1) != c1
assert old_alias(s1, "peer", (0x0100007F << 16) | 0x8F89) != p1
assert new_alias(s1, "peer", (0x0100007F << 16) | 0x8F89) != p1

end_one = check_accounting("one", one)
end_two = check_accounting("two", two)
assert end_one["lines_dropped"] == 0 and end_two["lines_dropped"] == 0
assert end_one["queue_overflow_dropped"] == 0 and end_two["queue_overflow_dropped"] == 0
assert end_one["late_rejected"] == 0 and end_two["late_rejected"] == 0
assert isinstance((session(one).get("build") or {}).get("hash_ms"), (int, float)), (
    "session must record the writer-side build hash cost"
)

# The module path is an internal job only; only its basename and hash may appear.
text_one = open(one_path, encoding="utf-8").read()
assert bin_path not in text_one, "module absolute path leaked into the JSONL"
module = next(
    r for r in one
    if r.get("type") == "event" and r.get("cat") == "build" and r.get("name") == "module"
)
assert module.get("file") == os.path.basename(bin_path), module.get("file")
assert len(module.get("sha256", "")) == 64, "module hash missing"

# The approximate battle block opens on the first peer sample and closes at session end.
assert any(
    r.get("type") == "event" and r.get("cat") == "battle" and r.get("name") == "start"
    for r in one
), "battle/start missing"
assert any(
    r.get("type") == "event" and r.get("cat") == "battle" and r.get("name") == "end"
    and r.get("reason") == "session_end"
    for r in one
), "battle/end at session end missing"

# Saturation must be proven from the file, not just from the internal stats line.
end_sat = check_accounting("sat", sat)
assert end_sat["records_written"] == 0, end_sat["records_written"]
assert end_sat["lines_written"] == 1, end_sat["lines_written"]
assert len(sat) == 2, f"saturated file has {len(sat)} lines, expected session+session_end"
assert end_sat["lines_dropped"] == 5000, end_sat["lines_dropped"]
assert end_sat["queue_overflow_dropped"] == 5000, end_sat["queue_overflow_dropped"]
assert end_sat["late_rejected"] == 0, end_sat["late_rejected"]
assert end_sat["queue_high_water"] == 0, end_sat["queue_high_water"]
assert end_sat["queue_limit_lines"] == 1, end_sat["queue_limit_lines"]
assert end_sat["queue_limit_bytes"] == 1, end_sat["queue_limit_bytes"]

# Shipped rollback modes and the ring stress must all have valid accounting, and the refusal
# reason / positive install / 2P / privacy canary must be visible in the file.
def only_jsonl(directory):
    diag = os.path.join(directory, "net-diag")
    files = [os.path.join(diag, name) for name in os.listdir(diag) if name.endswith(".jsonl")]
    assert len(files) == 1, files
    return files[0]

for label, directory in (("refuse", refuse_dir), ("title", title_dir), ("vtable", vtable_dir),
                         ("positive", positive_dir), ("twop", twop_dir), ("ring", ring_dir)):
    check_accounting(label, records(only_jsonl(directory)))

refuse_text = open(only_jsonl(refuse_dir), encoding="utf-8").read()
assert '"hook_unavailable"' in refuse_text and '"reason":"bytes"' in refuse_text
title_text = open(only_jsonl(title_dir), encoding="utf-8").read()
assert '"hook_unavailable"' in title_text and '"reason":"title"' in title_text
vtable_text = open(only_jsonl(vtable_dir), encoding="utf-8").read()
assert '"hook_unavailable"' in vtable_text and '"reason":"vtable"' in vtable_text
positive_text = open(only_jsonl(positive_dir), encoding="utf-8").read()
assert '"name":"hook","hook":"install"' in positive_text
twop_text = open(only_jsonl(twop_dir), encoding="utf-8").read()
assert '"name":"aggregate"' in twop_text and '"p":[[0,' in twop_text and ',[1,' in twop_text
assert "deadbeef" not in twop_text and "cafef00d" not in twop_text and "a5a5a5a5" not in twop_text
ring_end = check_accounting("ring", records(only_jsonl(ring_dir)))
assert ring_end.get("input_dropped", 0) > 0, ring_end
assert ring_end.get("input_queued", 0) + ring_end.get("input_dropped", 0) == 160000, ring_end
assert '"name":"aggregate"' in open(only_jsonl(ring_dir), encoding="utf-8").read()

flight_end = check_accounting("flight", records(only_jsonl(flight_dir)))
flight_text = open(only_jsonl(flight_dir), encoding="utf-8").read()
assert '"name":"aggregate"' in flight_text, "flight run has no aggregates"
assert '"name":"baseline","startup":true' in flight_text, "startup baseline window missing"
assert '"duration_ms":5000' in flight_text, "startup window is not 5 seconds"
assert flight_end.get("input_detail_frames", 0) > 0, flight_end
assert flight_end.get("input_captures", 0) == 0, flight_end
assert flight_end.get("input_end_captures", 0) == 1, flight_end
assert '"name":"battle_end"' in flight_text, "end-of-battle flush missing"
end_text = open(only_jsonl(end_dir), encoding="utf-8").read()
assert '"name":"stall","reason":"serial_stall"' in end_text, "serial-stall capture missing"
assert '"name":"battle_end","reason":"serial_stall"' not in end_text, "stall wrote a battle_end"
assert '"name":"battle_end","reason":"session_end"' in end_text, "real end after stall missing"
check_accounting("end", records(only_jsonl(end_dir)))
recovery_text = open(only_jsonl(recovery_dir), encoding="utf-8").read()
assert recovery_text.count('"name":"stall"') == 1, "recovery stall count"
assert recovery_text.count('"name":"battle_end"') == 1, "recovery end count"
assert '"name":"battle_end","reason":"session_end"' in recovery_text, "recovery reason"
check_accounting("recovery", records(only_jsonl(recovery_dir)))

for directory in (one_dir, two_dir):
    mode = stat.S_IMODE(os.stat(directory).st_mode)
    assert mode == 0o700, f"{directory} mode {oct(mode)} != 0700"
for jsonl in (one_path, two_path, sat_path):
    mode = stat.S_IMODE(os.stat(jsonl).st_mode)
    assert mode == 0o600, f"{jsonl} mode {oct(mode)} != 0600"
for user_dir in (one_user, two_user, off_user, sat_user):
    mode = stat.S_IMODE(os.stat(user_dir).st_mode)
    assert mode == 0o755, f"{user_dir} mode {oct(mode)} != 0755 (writer altered user dir)"

assert any(r.get("type") == "session" for r in sat), "saturation file lost its session record"
assert any(r.get("type") == "session_end" for r in sat), "saturation file lost session_end"
print("privacy-ok: independent salt/id, aliases not reproducible, parent unchanged, "
      "modes 0700/0600, accounting matches file, queue bounded")
PY

echo "net-diag-test: PASS"
