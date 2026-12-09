#!/usr/bin/env python3
# S3 regressions for the gvnet-server exposure limits. Runs the real binary on loopback: no
# game, no plugins, no user files. The caller supplies the binary path (see
# tests/run-server-exposure-test.sh).
import json
import os
import random
import re
import socket
import struct
import subprocess
import sys
import threading
import time

BIN = sys.argv[1] if len(sys.argv) > 1 else "gvnet-server"
BASE_PORT = 32433


class Server:
    def __init__(self, args, bind="127.0.0.1", port=None, assume_host=True, env_extra=None):
        global BASE_PORT
        self.port = port or BASE_PORT
        BASE_PORT += 10
        env = dict(os.environ)
        env.pop("GVNET_PASSWORD", None)
        env.pop("GVNET_STATUS_TOKEN", None)
        env.pop("GVNET_TEST_ASSUME_HOST", None)
        # Test-only build hook: the suite runs inside Podman, where InContainer() is true by
        # design. LAN scenarios set this to exercise native host classification; the shipped
        # binaries are built without GVNET_TEST_ALLOW_HOST_OVERRIDE and ignore it.
        if assume_host:
            env["GVNET_TEST_ASSUME_HOST"] = "1"
        if env_extra:
            env.update(env_extra)
        self.proc = subprocess.Popen(
            [BIN, "--bind", bind, "--port", str(self.port), "--status-port", "0",
             "--name", "exposure-test"] + args,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env,
        )
        self.lines = []
        self.ready = threading.Event()
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()
        if not self.ready.wait(10):
            self.stop()
            raise RuntimeError("server did not start: " + "".join(self.lines))

    def _read(self):
        for line in self.proc.stdout:
            self.lines.append(line)
            if "listening on" in line:
                self.ready.set()
        self.ready.set()

    def stop(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(5)

    def log(self):
        return "".join(self.lines)


def expect_start_failure(args, timeout=6.0):
    """Run a server that must refuse to start; return (returncode, output)."""
    global BASE_PORT
    port = BASE_PORT
    BASE_PORT += 10
    env = dict(os.environ)
    env.pop("GVNET_PASSWORD", None)
    env.pop("GVNET_STATUS_TOKEN", None)
    env["GVNET_TEST_ASSUME_HOST"] = "1"
    proc = subprocess.Popen(
        [BIN, "--bind", "127.0.0.1", "--port", str(port), "--status-port", "0",
         "--name", "exposure-test"] + args,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env,
    )
    try:
        out, _ = proc.communicate(timeout=timeout)
        return proc.returncode, out
    except subprocess.TimeoutExpired:
        proc.kill()
        out, _ = proc.communicate()
        return None, out


def connect(port, timeout=3.0):
    s = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    s.settimeout(timeout)
    return s


def expect_closed(s, timeout=3.0):
    """Return True when the peer closes or the socket errors within timeout."""
    end = time.time() + timeout
    while time.time() < end:
        try:
            s.settimeout(max(0.05, end - time.time()))
            if s.recv(4096) == b"":
                return True
        except (socket.timeout, BlockingIOError):
            continue
        except OSError:
            return True
    return False


def still_open(s):
    try:
        s.setblocking(False)
        try:
            data = s.recv(1)
        except BlockingIOError:
            return True
        return data != b""
    except OSError:
        return False
    finally:
        s.setblocking(True)


def drain_server_info(s):
    s.settimeout(2.0)
    try:
        hdr = recv_exact(s, 15)
        _, _, size, _ = struct.unpack("<BH I Q", hdr)
        if size > 15:
            recv_exact(s, size - 15)
        return True
    except (socket.timeout, EOFError):
        return False


def frame(cmd, ident, payload=b""):
    return struct.pack("<BH I Q", 0, cmd, 15 + len(payload), ident) + payload


def scenario_login_deadline():
    srv = Server(["--login-timeout", "1", "--conn-rate", "6000", "--conn-burst", "6000",
                  "--max-unauth", "8"])
    try:
        # Idle socket: closed at the accept-relative deadline.
        s = connect(srv.port)
        t0 = time.time()
        assert expect_closed(s, 4.0), "idle unauthenticated connection was not closed"
        assert 0.5 <= time.time() - t0 <= 4.0, "login deadline not near 1 s"
        s.close()

        # A partial-frame trickle must not extend the deadline (it is not last_rx based).
        s = connect(srv.port)
        t0 = time.time()
        for _ in range(8):
            try:
                s.send(b"\x00")
            except OSError:
                break
            time.sleep(0.3)
        assert expect_closed(s, 2.5), "partial-frame trickle kept an unauthenticated slot"
        assert time.time() - t0 < 5.0
        s.close()
        assert "WARNING" not in srv.log(), "loopback bind warned about public exposure"
    finally:
        srv.stop()


def scenario_unauth_cap():
    srv = Server(["--max-unauth", "2", "--max-unauth-per-ip", "8", "--login-timeout", "30",
                  "--conn-rate", "6000", "--conn-burst", "6000"])
    try:
        first = connect(srv.port)
        second = connect(srv.port)
        assert drain_server_info(first) and drain_server_info(second)
        third = connect(srv.port)
        t0 = time.time()
        assert expect_closed(third, 2.0), "third unauthenticated connection was accepted"
        assert time.time() - t0 < 2.0
        third.close()
        assert still_open(first) and still_open(second), "cap closed an existing connection"
        first.close()
        second.close()
    finally:
        srv.stop()


def scenario_connection_rate():
    srv = Server(["--conn-rate", "2", "--conn-burst", "2", "--max-unauth", "64",
                  "--login-timeout", "60"])
    try:
        held = [connect(srv.port), connect(srv.port)]
        for s in held:
            assert drain_server_info(s)
        rejected = 0
        for _ in range(4):
            s = connect(srv.port)
            if expect_closed(s, 2.0):
                rejected += 1
            s.close()
        assert rejected >= 3, f"per-IP rate limit let {4 - rejected}/4 extra connections through"
        for s in held:
            s.close()
    finally:
        srv.stop()


def scenario_lan_default_burst():
    # Default-style limits must keep an ordinary LAN reconnect burst working.
    srv = Server(["--max-unauth", "64", "--max-unauth-per-ip", "8", "--login-timeout", "30"])
    try:
        for _ in range(10):
            s = connect(srv.port)
            assert drain_server_info(s), "default limits rejected a normal LAN connection"
            s.close()
    finally:
        srv.stop()


def scenario_command_rate():
    srv = Server(["--cmd-rate", "4", "--cmd-burst", "4", "--conn-rate", "6000",
                  "--conn-burst", "6000", "--max-unauth", "8"])
    try:
        s = connect(srv.port)
        assert drain_server_info(s)
        # Create is allowed before sign-in; an empty payload fails Decode but still counts as a
        # command. A flood must be cut off rather than parsed forever.
        s.sendall(b"".join(frame(2, i) for i in range(40)))
        t0 = time.time()
        assert expect_closed(s, 3.0), "command flood did not disconnect the connection"
        assert time.time() - t0 < 3.0
        s.close()
    finally:
        srv.stop()


def varint(value):
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            return bytes(out)


def pfield(number, text):
    raw = text.encode()
    return varint((number << 3) | 2) + varint(len(raw)) + raw


def recv_exact(s, n):
    buf = b""
    while len(buf) < n:
        chunk = s.recv(n - len(buf))
        if not chunk:
            raise EOFError("connection closed")
        buf += chunk
    return buf


def login_reply_error(s, npid, title, token):
    msg = pfield(1, npid) + pfield(3, token) + pfield(4, title)
    payload = struct.pack("<I", len(msg)) + msg
    s.sendall(frame(0, 1, payload))
    # The server may prepend Notification 12 (the per-session UDP binding token) before the
    # login reply. It is a server->client notification, not the reply; skip it.
    while True:
        hdr = recv_exact(s, 15)
        ptype, cmd, size, _ = struct.unpack("<BH I Q", hdr)
        body = recv_exact(s, size - 15)
        if ptype == 2:
            continue
        assert ptype == 1 and cmd == 0 and size >= 16, (ptype, cmd, size)
        return body[0]


def scenario_local_legacy_login():
    # LAN regression at the socket level: a local peer keeps the old contract, empty token =
    # public lobby and a short LAN code = that lobby. Neither is registered for internet entry.
    srv = Server(["--max-unauth", "64", "--max-unauth-per-ip", "8", "--login-timeout", "30"])
    try:
        for npid, token in (("lan-public", ""), ("lan-short", "LAN1")):
            s = connect(srv.port)
            assert drain_server_info(s)
            assert login_reply_error(s, npid, "CUSA18758", token) == 0, "LAN login failed"
            s.close()
    finally:
        srv.stop()


def scenario_unauth_per_source_cap():
    srv = Server(["--max-unauth", "16", "--max-unauth-per-ip", "2", "--login-timeout", "30",
                  "--conn-rate", "6000", "--conn-burst", "6000"])
    try:
        held = [connect(srv.port), connect(srv.port)]
        for s in held:
            assert drain_server_info(s)
        third = connect(srv.port)
        assert expect_closed(third, 2.0), "per-source unauth cap let a third slot through"
        third.close()
        assert still_open(held[0]) and still_open(held[1])
        for s in held:
            s.close()
    finally:
        srv.stop()


def scenario_container_fail_closed():
    # A detected container always treats every peer as INTERNET, so the empty/short LAN token is
    # refused. This is the published-port/NAT bypass regression.
    def in_container():
        if any(os.path.exists(p) for p in ("/run/.containerenv", "/.dockerenv",
                                           "/run/systemd/container", "/dev/.lxc", "/dev/lxd",
                                           "/run/WSL", "/var/run/secrets/kubernetes.io")):
            return True
        if os.environ.get("KUBERNETES_SERVICE_HOST"):
            return True
        try:
            env = open("/proc/1/environ", "rb").read()
            if b"container=" in env:
                return True
        except OSError:
            pass
        try:
            text = open("/proc/1/cgroup", "r", errors="ignore").read()
            release = open("/proc/sys/kernel/osrelease", "r", errors="ignore").read().lower()
        except OSError:
            return False
        return (any(m in text for m in ("docker", "libpod", "kubepods", "containerd", "lxc",
                                        "machine-", "nspawn"))
                or "microsoft" in release or "wsl" in release)

    if not in_container():
        return "skip"
    srv = Server(["--max-unauth", "8", "--login-timeout", "30"], assume_host=False)
    try:
        s = connect(srv.port)
        assert drain_server_info(s)
        err = login_reply_error(s, "contained-client", "CUSA18758", "")
        assert err != 0, "container accepted an empty LAN token"
        assert expect_closed(s, 2.0), "container fail-closed rejection did not close the socket"
        s.close()
        s = connect(srv.port)
        assert drain_server_info(s)
        assert login_reply_error(s, "contained-client2", "CUSA18758", "LAN1") != 0
        s.close()
        log = srv.log()
        assert "running in a container" in log and "codes-only" in log
    finally:
        srv.stop()


def make_strong_code():
    alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567"
    raw = "".join(random.SystemRandom().choice(alphabet) for _ in range(16))
    return "-".join(raw[i:i + 4] for i in range(0, 16, 4))


def scenario_proxy_notice():
    # SSH -R/stunnel/socat normally target loopback, so the forwarder notice must print there
    # too, not only for a non-loopback bind.
    srv = Server(["--max-unauth", "8", "--login-timeout", "30"], bind="127.0.0.1")
    try:
        log = srv.log()
        assert "reverse proxy" in log and "all-peers-internet" in log, \
            "loopback bind did not print the forwarder notice"
    finally:
        srv.stop()


def scenario_all_peers_internet():
    # --all-peers-internet is the safe proxy/-p mode: even a loopback/LAN-looking peer needs a
    # registered code. Empty and short LAN tokens must be refused and the socket closed.
    code = make_strong_code()
    srv = Server(["--all-peers-internet", "--room-code", code, "--max-unauth", "8",
                  "--login-timeout", "30", "--conn-rate", "6000", "--conn-burst", "6000"])
    try:
        assert "all peers are treated as INTERNET" in srv.log()
        s = connect(srv.port)
        assert drain_server_info(s)
        assert login_reply_error(s, "net-code-ok", "CUSA18758", code) == 0, \
            "pre-registered --room-code was not accepted"
        s.close()
        for token in ("", "LAN1"):
            s = connect(srv.port)
            assert drain_server_info(s)
            assert login_reply_error(s, "net-refused", "CUSA18758", token) != 0, \
                "--all-peers-internet accepted a non-code token"
            assert expect_closed(s, 2.0), "internet refusal did not close the socket"
            s.close()
        assert code not in srv.log(), "--room-code was logged"
    finally:
        srv.stop()


SHORT_ALPHABET = "0123456789ABCDEFGHJKMNPQRSTVWXYZ"
# New generated codes: 12 Crockford characters grouped 4-4-4. The alphabet excludes I, L, O, U.
SHORT_CODE_RE = re.compile(r"[0-9A-HJKMNP-TV-Z]{4}(?:-[0-9A-HJKMNP-TV-Z]{4}){2}")
# Legacy codes: 16 RFC 4648 base32 characters grouped 4-4-4-4, still accepted for entry.
LEGACY_CODE_RE = re.compile(r"[A-Z2-7]{4}(?:-[A-Z2-7]{4}){3}")


def short_code_value(code):
    """Decode an ungrouped 12-character Crockford code to its 60-bit value."""
    raw = code.replace("-", "")
    assert len(raw) == 12, f"short code is not 12 characters: {code}"
    value = 0
    for ch in raw:
        value = (value << 5) | SHORT_ALPHABET.index(ch)
    return value


def scenario_generated_room_code():
    base = os.environ.get("TMPDIR", ".")
    codes = []
    generated = 8
    for index in range(generated):
        path = os.path.join(base, f"generated-{os.getpid()}-{index}.code")
        try:
            os.unlink(path)
        except OSError:
            pass
        srv = Server(["--all-peers-internet", "--generate-room-code", "--room-code-out", path,
                      "--max-unauth", "8", "--login-timeout", "30", "--conn-rate", "6000",
                      "--conn-burst", "6000"])
        try:
            log = srv.log()
            assert path in log, "generated-code path was not printed"
            with open(path, "r", encoding="ascii") as handle:
                code = handle.read().strip()
            assert code not in log, "generated room code appeared in stdout/stderr"
            assert SHORT_CODE_RE.fullmatch(code), \
                f"generated file does not hold a grouped 12-char Crockford code: {code}"
            # 12 Crockford characters carry 60 bits; the generator keeps the top 3 zero.
            assert short_code_value(code) < (1 << 57), "generated code is not 57 bits"
            codes.append(code)
            if index == 0:
                assert (os.stat(path).st_mode & 0o777) == 0o600, \
                    "generated code file is not mode 0600"
                s = connect(srv.port)
                assert drain_server_info(s)
                assert login_reply_error(s, "generated-ok", "CUSA18758", code) == 0, \
                    "generated code was not registered"
                s.close()
                # O_EXCL: a second generation to the same path must fail.
                rc, out = expect_start_failure(
                    ["--all-peers-internet", "--generate-room-code", "--room-code-out", path])
                assert rc not in (0, None), "second generation overwrote an existing code file"
                assert code not in out, "failure path printed the code"
        finally:
            srv.stop()
            try:
                os.unlink(path)
            except OSError:
                pass
    assert len(set(codes)) == generated, "generated room codes repeated"


def scenario_generated_room_code_default():
    home = os.path.join(os.environ.get("TMPDIR", "."), f"code-home-{os.getpid()}")
    path = os.path.join(home, ".local", "share", "gvnet", "room-code")
    try:
        os.unlink(path)
    except OSError:
        pass
    srv = Server(["--all-peers-internet", "--generate-room-code", "--max-unauth", "8",
                  "--login-timeout", "30"],
                 env_extra={"HOME": home, "XDG_DATA_HOME": ""})
    try:
        log = srv.log()
        assert not SHORT_CODE_RE.search(log), "generated room code appeared in stdout/stderr"
        with open(path, "r", encoding="ascii") as handle:
            code = handle.read().strip()
        assert SHORT_CODE_RE.fullmatch(code), \
            "default-path file does not hold a grouped 12-char Crockford code"
        assert short_code_value(code) < (1 << 57), "default-path code is not 57 bits"
        assert (os.stat(path).st_mode & 0o777) == 0o600
        assert (os.stat(os.path.dirname(path)).st_mode & 0o777) == 0o700, \
            "default data directory is not mode 0700"
        s = connect(srv.port)
        assert drain_server_info(s)
        assert login_reply_error(s, "default-ok", "CUSA18758", code) == 0
        s.close()
    finally:
        srv.stop()
        import shutil
        shutil.rmtree(home, ignore_errors=True)


def scenario_legacy_room_code():
    # The old 16-character A-Z2-7 code remains valid for internet entry alongside the new
    # 12-character Crockford code.
    code = make_strong_code()
    assert LEGACY_CODE_RE.fullmatch(code), code
    srv = Server(["--all-peers-internet", "--room-code", code, "--max-unauth", "8",
                  "--login-timeout", "30", "--conn-rate", "6000", "--conn-burst", "6000"])
    try:
        s = connect(srv.port)
        assert drain_server_info(s)
        assert login_reply_error(s, "legacy-ok", "CUSA18758", code) == 0, \
            "legacy 16-char room code was not accepted"
        s.close()
        assert code not in srv.log(), "legacy room code was logged"
    finally:
        srv.stop()


def wait_for_discovery(srv, timeout=3.0):
    """Wait until --announce has bound the UDP discovery port."""
    end = time.time() + timeout
    while time.time() < end:
        if "announcing on the LAN" in srv.log():
            return
        time.sleep(0.05)
    raise AssertionError("server did not start discovery: " + srv.log())


def query_discovery(port, timeout=2.0):
    """Send the unicast discovery query from loopback and return the parsed JSON reply."""
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.bind(("127.0.0.1", 0))
        sock.settimeout(timeout)
        sock.sendto(b"GVNET1 ?", ("127.0.0.1", port))
        data, source = sock.recvfrom(4096)
    finally:
        sock.close()
    assert source == ("127.0.0.1", port), f"reply came from {source}"
    text = data.decode("ascii")
    assert text.startswith("GVNET1 "), text
    return json.loads(text[len("GVNET1 "):])


def write_codes_file(name, *codes):
    base = os.environ.get("TMPDIR", ".")
    path = os.path.join(base, f"{name}-{os.getpid()}.txt")
    with open(path, "w", encoding="ascii") as handle:
        handle.write("# test codes\n")
        for code in codes:
            handle.write(code + "\n")
    os.chmod(path, 0o600)
    return path


def next_ports():
    """Reserve a TCP port and its adjacent discovery port (both >= 32333)."""
    global BASE_PORT
    tcp = BASE_PORT
    BASE_PORT += 10
    return tcp, tcp + 5


def scenario_discovery_local_code():
    # A LOCAL discovery query gets the launcher's single code so LAN guests need no typing.
    code = make_strong_code()
    path = write_codes_file("discovery-local", code)
    tcp, discovery = next_ports()
    try:
        srv = Server(["--announce", "--discovery-port", str(discovery),
                      "--room-codes-file", path, "--max-unauth", "8",
                      "--login-timeout", "30"], port=tcp)
        try:
            wait_for_discovery(srv)
            reply = query_discovery(discovery)
            assert reply.get("room_code") == code.replace("-", ""), \
                f"LOCAL discovery did not carry the ungrouped code: {reply}"
            assert reply.get("addr") == "127.0.0.1", reply
            assert code not in srv.log(), "discovery leaked the code into the log"
            # The per-source limiter still applies: an immediate second query is dropped.
            sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            try:
                sock.bind(("127.0.0.1", 0))
                sock.settimeout(0.5)
                sock.sendto(b"GVNET1 ?", ("127.0.0.1", discovery))
                try:
                    sock.recvfrom(4096)
                    raise AssertionError("per-source discovery rate limit was not applied")
                except socket.timeout:
                    pass
            finally:
                sock.close()
        finally:
            srv.stop()
    finally:
        os.unlink(path)


def scenario_discovery_internet_no_code():
    # A detected container treats every peer as INTERNET. Discovery must not hand the code out.
    code = make_strong_code()
    path = write_codes_file("discovery-internet", code)
    tcp, discovery = next_ports()
    try:
        srv = Server(["--announce", "--discovery-port", str(discovery),
                      "--room-codes-file", path, "--max-unauth", "8",
                      "--login-timeout", "30"], port=tcp, assume_host=False)
        try:
            if "running in a container" not in srv.log():
                return "skip"
            wait_for_discovery(srv)
            reply = query_discovery(discovery)
            assert "room_code" not in reply, f"INTERNET discovery carried the code: {reply}"
            assert reply.get("protocol") == 1, reply
            assert code not in srv.log(), "discovery leaked the code into the log"
        finally:
            srv.stop()
    finally:
        os.unlink(path)


def scenario_discovery_all_peers_no_code():
    code = make_strong_code()
    path = write_codes_file("discovery-all-peers", code)
    tcp, discovery = next_ports()
    try:
        srv = Server(["--all-peers-internet", "--announce", "--discovery-port",
                      str(discovery), "--room-codes-file", path, "--max-unauth", "8",
                      "--login-timeout", "30"], port=tcp)
        try:
            assert "all peers are treated as INTERNET" in srv.log()
            wait_for_discovery(srv)
            reply = query_discovery(discovery)
            assert "room_code" not in reply, f"--all-peers-internet leaked the code: {reply}"
            assert code not in srv.log(), "discovery leaked the code into the log"
        finally:
            srv.stop()
    finally:
        os.unlink(path)


def scenario_discovery_several_codes():
    # Several codes: omit the field rather than guess which lobby the host meant.
    one = make_strong_code()
    two = make_strong_code()
    path = write_codes_file("discovery-several", one, two)
    tcp, discovery = next_ports()
    try:
        srv = Server(["--announce", "--discovery-port", str(discovery),
                      "--room-codes-file", path, "--max-unauth", "8",
                      "--login-timeout", "30"], port=tcp)
        try:
            wait_for_discovery(srv)
            reply = query_discovery(discovery)
            assert "room_code" not in reply, f"several codes still advertised one: {reply}"
            log = srv.log()
            assert one not in log and two not in log, "discovery leaked a code into the log"
        finally:
            srv.stop()
    finally:
        os.unlink(path)


def scenario_discovery_duplicate_codes():
    # The same code written twice is still one lobby, so the field is advertised.
    code = make_strong_code()
    path = write_codes_file("discovery-duplicate", code, code)
    tcp, discovery = next_ports()
    try:
        srv = Server(["--announce", "--discovery-port", str(discovery),
                      "--room-codes-file", path, "--max-unauth", "8",
                      "--login-timeout", "30"], port=tcp)
        try:
            wait_for_discovery(srv)
            reply = query_discovery(discovery)
            assert reply.get("room_code") == code.replace("-", ""), \
                f"duplicate identical codes suppressed the field: {reply}"
            assert code not in srv.log(), "discovery leaked the code into the log"
        finally:
            srv.stop()
    finally:
        os.unlink(path)


def scenario_room_codes_file():
    code = make_strong_code()
    base = os.environ.get("TMPDIR", ".")
    path = os.path.join(base, f"room-codes-{os.getpid()}.txt")
    try:
        with open(path, "w", encoding="ascii") as handle:
            handle.write("# test codes\n" + code + "\n")
        os.chmod(path, 0o600)
        srv = Server(["--all-peers-internet", "--room-codes-file", path, "--max-unauth", "8",
                      "--login-timeout", "30", "--conn-rate", "6000", "--conn-burst", "6000"])
        try:
            s = connect(srv.port)
            assert drain_server_info(s)
            assert login_reply_error(s, "file-code-ok", "CUSA18758", code) == 0, \
                "--room-codes-file code was not registered"
            s.close()
            assert code not in srv.log(), "room-codes-file code was logged"
        finally:
            srv.stop()

        def must_refuse(label, expected):
            rc, out = expect_start_failure(
                ["--all-peers-internet", "--room-codes-file", path])
            assert rc not in (0, None), f"{label} room-codes file was accepted"
            assert expected in out, f"{label} refusal did not mention {expected!r}: {out}"
            assert code not in out, f"{label} refusal logged the code"

        os.chmod(path, 0o640)
        must_refuse("group-readable", "0600")
        os.chmod(path, 0o644)
        must_refuse("world-readable", "0600")

        link = path + ".link"
        try:
            os.unlink(link)
        except OSError:
            pass
        os.symlink(path, link)
        try:
            os.chmod(path, 0o600)
            rc, out = expect_start_failure(
                ["--all-peers-internet", "--room-codes-file", link])
            assert rc not in (0, None), "symlink room-codes file was accepted"
            assert code not in out
        finally:
            os.unlink(link)

        fifo = path + ".fifo"
        try:
            os.unlink(fifo)
        except OSError:
            pass
        os.mkfifo(fifo, 0o600)
        try:
            rc, out = expect_start_failure(
                ["--all-peers-internet", "--room-codes-file", fifo])
            assert rc not in (0, None), "FIFO room-codes file was accepted"
            assert "not a regular file" in out, f"FIFO refusal was unclear: {out}"
            assert code not in out
        finally:
            os.unlink(fifo)

        if os.geteuid() == 0:
            os.chown(path, 65534, 65534)
            os.chmod(path, 0o600)
            rc, out = expect_start_failure(
                ["--all-peers-internet", "--room-codes-file", path])
            assert rc not in (0, None), "room-codes file owned by another uid was accepted"
            assert "owned by uid" in out, f"owner refusal was unclear: {out}"
            assert code not in out
    finally:
        try:
            os.unlink(path)
        except OSError:
            pass


def main():
    scenarios = [
        ("login deadline", scenario_login_deadline),
        ("unauthenticated cap", scenario_unauth_cap),
        ("per-source unauth cap", scenario_unauth_per_source_cap),
        ("container fail closed", scenario_container_fail_closed),
        ("proxy notice", scenario_proxy_notice),
        ("all peers internet", scenario_all_peers_internet),
        ("generated room code", scenario_generated_room_code),
        ("generated default path", scenario_generated_room_code_default),
        ("legacy 16-char room code", scenario_legacy_room_code),
        ("room codes file", scenario_room_codes_file),
        ("discovery local code", scenario_discovery_local_code),
        ("discovery internet no code", scenario_discovery_internet_no_code),
        ("discovery all-peers no code", scenario_discovery_all_peers_no_code),
        ("discovery several codes", scenario_discovery_several_codes),
        ("discovery duplicate codes", scenario_discovery_duplicate_codes),
        ("per-IP connection rate", scenario_connection_rate),
        ("LAN default burst", scenario_lan_default_burst),
        ("LAN legacy login", scenario_local_legacy_login),
        ("command rate", scenario_command_rate),
    ]
    if os.environ.get("GVNET_EXPOSURE_NO_CONTAINER") == "1":
        scenarios = [item for item in scenarios if item[0] != "container fail closed"]
    skipped = 0
    for name, fn in scenarios:
        if fn() == "skip":
            print(f"skip: {name} (not applicable in this environment)")
            skipped += 1
        else:
            print(f"ok: {name}")
    if skipped:
        print(f"server-exposure-test: PASS ({skipped} skipped)")
    else:
        print("server-exposure-test: PASS")


if __name__ == "__main__":
    main()
