#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Recording fake IGD for Wine gate case W5 (DESIGN §9.2).

It answers SSDP M-SEARCH on UDP 1900 with one IGD location, serves a minimal device
description and answers the four SOAP calls miniupnpc needs for ``UPNPIGD_IsConnected``,
``UPNP_GetExternalIPAddress``, ``UPNP_AddPortMapping`` and ``UPNP_DeletePortMapping``.
Every SSDP packet and HTTP request is appended to a JSON-lines file so the gate can prove that
an off setting produced no discovery at all and an on setting reached this recorder.

Run: fake_igd.py --http-port 38080 --seconds 8 --record out.jsonl
"""

import argparse
import ctypes
import fcntl
import http.server
import json
import re
import socket
import struct
import threading
import time
from datetime import datetime, timezone

SSDP_ADDR = "239.255.255.250"
SSDP_PORT = 1900
IGD_TYPE = "urn:schemas-upnp-org:device:InternetGatewayDevice:1"
WANIP = "urn:schemas-upnp-org:service:WANIPConnection:1"
WANCOMMON = "urn:schemas-upnp-org:service:WANCommonInterfaceConfig:1"

DESCRIPTION = """<?xml version="1.0"?>
<root xmlns="urn:schemas-upnp-org:device-1-0">
  <specVersion><major>1</major><minor>0</minor></specVersion>
  <device>
    <deviceType>urn:schemas-upnp-org:device:InternetGatewayDevice:1</deviceType>
    <friendlyName>Sanctuary fake IGD</friendlyName>
    <manufacturer>sanctuary-gate</manufacturer>
    <modelName>fake-igd</modelName>
    <UDN>uuid:2fac1234-31f8-11b4-a222-08002b34c003</UDN>
    <serviceList>
      <service>
        <serviceType>{common}</serviceType>
        <serviceId>urn:upnp-org:serviceId:WANCommonIFC1</serviceId>
        <controlURL>/ctl/common</controlURL>
        <eventSubURL>/evt/common</eventSubURL>
        <SCPDURL>/common.xml</SCPDURL>
      </service>
    </serviceList>
    <deviceList>
      <device>
        <deviceType>urn:schemas-upnp-org:device:WANDevice:1</deviceType>
        <friendlyName>WANDevice</friendlyName>
        <UDN>uuid:2fac1234-31f8-11b4-a222-08002b34c004</UDN>
        <serviceList>
          <service>
            <serviceType>{common}</serviceType>
            <serviceId>urn:upnp-org:serviceId:WANCommonIFC1</serviceId>
            <controlURL>/ctl/common</controlURL>
            <eventSubURL>/evt/common</eventSubURL>
            <SCPDURL>/common.xml</SCPDURL>
          </service>
        </serviceList>
        <deviceList>
          <device>
            <deviceType>urn:schemas-upnp-org:device:WANConnectionDevice:1</deviceType>
            <friendlyName>WANConnectionDevice</friendlyName>
            <UDN>uuid:2fac1234-31f8-11b4-a222-08002b34c005</UDN>
            <serviceList>
              <service>
                <serviceType>{wanip}</serviceType>
                <serviceId>urn:upnp-org:serviceId:WANIPConn1</serviceId>
                <controlURL>{control}</controlURL>
                <eventSubURL>/evt/ip</eventSubURL>
                <SCPDURL>/ip.xml</SCPDURL>
              </service>
            </serviceList>
          </device>
        </deviceList>
      </device>
    </deviceList>
  </device>
</root>
"""

def description(control_url):
    return DESCRIPTION.format(common=WANCOMMON, wanip=WANIP, control=control_url)


SCPD = """<?xml version="1.0"?>
<scpd xmlns="urn:schemas-upnp-org:service-1-0">
  <specVersion><major>1</major><minor>0</minor></specVersion>
  <actionList>
    <action><name>GetStatusInfo</name></action>
    <action><name>GetExternalIPAddress</name></action>
    <action><name>AddPortMapping</name></action>
    <action><name>DeletePortMapping</name></action>
    <action><name>GetCommonLinkProperties</name></action>
    <action><name>GetConnectionTypeInfo</name></action>
    <action><name>GetTotalBytesSent</name></action>
    <action><name>GetTotalBytesReceived</name></action>
  </actionList>
  <serviceStateTable/>
</scpd>
"""



class _RtEntry(ctypes.Structure):
    _fields_ = [
        ("rt_pad1", ctypes.c_ulong),
        ("rt_dst", ctypes.c_byte * 16),
        ("rt_gateway", ctypes.c_byte * 16),
        ("rt_genmask", ctypes.c_byte * 16),
        ("rt_flags", ctypes.c_ushort),
        ("rt_pad2", ctypes.c_short),
        ("rt_pad3", ctypes.c_ulong),
        ("rt_pad4", ctypes.c_void_p),
        ("rt_metric", ctypes.c_short),
        ("rt_dev", ctypes.c_char_p),
        ("rt_mtu", ctypes.c_ulong),
        ("rt_window", ctypes.c_ulong),
        ("rt_irtt", ctypes.c_ushort),
    ]


def _sockaddr(addr):
    sa = struct.pack("H", socket.AF_INET) + struct.pack("H", 0) + socket.inet_aton(addr) + b"\0" * 8
    return (ctypes.c_byte * 16).from_buffer_copy(sa)


def add_multicast_route():
    """Add 239.0.0.0/8 via the first non-loopback interface.

    A private podman network has an interface but no multicast route, so miniupnpc's sendto fails
    with WSAENETUNREACH. This is the only piece normally supplied by ``ip route``.
    """
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        for _, name in socket.if_nameindex():
            if name == "lo":
                continue
            try:
                ifreq = struct.pack("16s16s", name.encode(), b"\0" * 16)
                res = fcntl.ioctl(sock.fileno(), 0x8915, ifreq)  # SIOCGIFADDR
                _ = socket.inet_ntoa(res[20:24])
            except OSError:
                continue
            entry = _RtEntry()
            entry.rt_dst = _sockaddr("239.0.0.0")
            entry.rt_gateway = _sockaddr("0.0.0.0")
            entry.rt_genmask = _sockaddr("255.0.0.0")
            entry.rt_flags = 0x0001  # RTF_UP
            dev = ctypes.create_string_buffer(name.encode())
            entry.rt_dev = ctypes.cast(dev, ctypes.c_char_p)
            try:
                fcntl.ioctl(sock.fileno(), 0x890B, bytes(entry))  # SIOCADDRT
            except OSError:
                continue
            probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            try:
                probe.sendto(b"", ("239.255.255.251", 9))
            except OSError as exc:
                print(f"fake-igd: multicast route via {name} unusable: {exc}", flush=True)
                return
            finally:
                probe.close()
            print(f"fake-igd: multicast route via {name}", flush=True)
            return
    finally:
        sock.close()


def utc_now():
    return datetime.now(timezone.utc).isoformat()


class Recorder:
    def __init__(self, path):
        self.path = path
        self.lock = threading.Lock()
        self.ssdp = 0
        self.http = 0
        self.actions = {}

    def write(self, kind, **fields):
        with self.lock:
            with open(self.path, "a", encoding="utf-8") as out:
                out.write(json.dumps({"time": utc_now(), "kind": kind, **fields}) + "\n")
            if kind == "ssdp":
                self.ssdp += 1
            elif kind == "http":
                self.http += 1
                action = fields.get("action")
                if action:
                    self.actions[action] = self.actions.get(action, 0) + 1

    def summary(self):
        with self.lock:
            return {"ssdp": self.ssdp, "http": self.http, "actions": dict(self.actions)}


class Handler(http.server.BaseHTTPRequestHandler):
    server_version = "SanctuaryFakeIGD/1.0"
    protocol_version = "HTTP/1.1"

    def log_message(self, *_args):
        pass

    def soap_fault(self, code, text):
        body = ('<?xml version="1.0"?>'
                '<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/" '
                's:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/">'
                '<s:Body><s:Fault><faultcode>s:Client</faultcode>'
                f'<faultstring>{text}</faultstring><detail>'
                '<UPnPError xmlns="urn:schemas-upnp-org:control-1-0">'
                f'<errorCode>{code}</errorCode>'
                f'<errorDescription>{text}</errorDescription>'
                '</UPnPError></detail></s:Fault></s:Body></s:Envelope>').encode()
        self.send_response(500)
        self.send_header("Content-Type", 'text/xml; charset="utf-8"')
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        action = self.headers.get("SOAPAction", "").strip('"')
        self.server.recorder.write("http", method="GET", path=self.path,
                                   action=action.split("#")[-1] if action else None)
        if self.path in ("/rootDesc.xml", "/"):
            body = description(self.server.control_url).encode()
            content_type = 'text/xml; charset="utf-8"'
        elif self.path.endswith(".xml"):
            body = SCPD.encode()
            content_type = 'text/xml; charset="utf-8"'
        else:
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        body = self.rfile.read(length).decode("utf-8", "replace") if length else ""
        action = self.headers.get("SOAPAction", "").strip('"').split("#")[-1]
        fields = {}
        if action in ("AddPortMapping", "DeletePortMapping", "GetSpecificPortMappingEntry"):
            # Record what the caller asked the router for, so the gate can prove the exact
            # ports/protocol/lease and that the internal client is this host's LAN address.
            for name in ("ExternalPort", "Protocol", "InternalPort", "InternalClient",
                         "LeaseDuration", "PortMappingDescription"):
                found = re.search(
                    rf"<New{name}>(.*?)</New{name}>", body, re.DOTALL)
                if found:
                    fields[name.lower()] = found.group(1)
        self.server.recorder.write("http", method="POST", path=self.path, action=action,
                                   **fields)
        service = WANCOMMON if "/ctl/common" in self.path else WANIP
        if action == "GetSpecificPortMappingEntry":
            key = (fields.get("externalport", ""), fields.get("protocol", ""))
            if key in self.server.mappings:
                mapping = self.server.mappings[key]
                inner = (
                    f"<NewInternalClient>{mapping['client']}</NewInternalClient>"
                    f"<NewInternalPort>{mapping['port']}</NewInternalPort>"
                    "<NewPortMappingDescription>exmbo</NewPortMappingDescription>"
                    "<NewEnabled>1</NewEnabled>"
                    "<NewLeaseDuration>3600</NewLeaseDuration>")
            else:
                self.soap_fault(714, "NoSuchEntryInArray")
                return
        elif action == "AddPortMapping":
            if self.server.fail_add_first > 0:
                # Retry test: the first attempt is refused, a later one succeeds.
                self.server.fail_add_first -= 1
                self.soap_fault(501, "ActionFailed")
                return
            key = (fields.get("externalport", ""), fields.get("protocol", ""))
            if key in self.server.mappings and self.server.conflict_mode:
                self.soap_fault(718, "ConflictInMappingEntry")
                return
            self.server.mappings[key] = {
                "client": fields.get("internalclient", ""),
                "port": fields.get("internalport", ""),
            }
            inner = ""
        elif action == "DeletePortMapping":
            key = (fields.get("externalport", ""), fields.get("protocol", ""))
            self.server.mappings.pop(key, None)
            inner = ""
        elif action == "GetExternalIPAddress":
            # A refresh test: answer the first N calls, then fail (0 fails immediately, -1 never).
            if self.server.fail_external_after == 0:
                self.soap_fault(501, "ActionFailed")
                return
            if self.server.fail_external_after > 0:
                self.server.fail_external_after -= 1
            inner = ("<NewExternalIPAddress>203.0.113.7</NewExternalIPAddress>")
        elif action == "GetStatusInfo":
            inner = ("<NewConnectionStatus>Connected</NewConnectionStatus>"
                     "<NewLastConnectionError>ERROR_NONE</NewLastConnectionError>"
                     "<NewUptime>3600</NewUptime>")
        elif action == "GetCommonLinkProperties":
            inner = ("<NewWANAccessType>Ethernet</NewWANAccessType>"
                     "<NewLayer1UpstreamMaxBitRate>100000000</NewLayer1UpstreamMaxBitRate>"
                     "<NewLayer1DownstreamMaxBitRate>100000000</NewLayer1DownstreamMaxBitRate>"
                     "<NewPhysicalLinkStatus>Up</NewPhysicalLinkStatus>")
        elif action == "GetConnectionTypeInfo":
            inner = ("<NewConnectionType>IP_Routed</NewConnectionType>"
                     "<NewPossibleConnectionTypes>IP_Routed</NewPossibleConnectionTypes>")
        elif action == "GetTotalBytesSent":
            inner = "<NewTotalBytesSent>0</NewTotalBytesSent>"
        elif action == "GetTotalBytesReceived":
            inner = "<NewTotalBytesReceived>0</NewTotalBytesReceived>"
        else:
            inner = ""
        body = ('<?xml version="1.0"?>'
                '<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/" '
                's:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/">'
                f'<s:Body><u:{action}Response xmlns:u="{service}">{inner}'
                f'</u:{action}Response></s:Body></s:Envelope>').encode()
        self.send_response(200)
        self.send_header("Content-Type", 'text/xml; charset="utf-8"')
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True
    control_url = "/ctl/ip"
    mappings = {}
    conflict_mode = False
    fail_add_first = 0
    # -1: always answer the external IP; 0: fail every call; N: answer N, then fail.
    fail_external_after = -1


def ssdp_loop(recorder, stop, http_port, advertise_ip):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        sock.bind(("", SSDP_PORT))
    except OSError as exc:
        print(f"fake-igd: cannot bind UDP {SSDP_PORT}: {exc}", flush=True)
        raise
    group = socket.inet_aton(SSDP_ADDR)
    for iface in ("0.0.0.0", "127.0.0.1"):
        try:
            sock.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP,
                            group + socket.inet_aton(iface))
        except OSError:
            pass
    sock.settimeout(0.2)
    while not stop.is_set():
        try:
            data, addr = sock.recvfrom(4096)
        except socket.timeout:
            continue
        text = data.decode("latin-1", "replace")
        recorder.write("ssdp", source=f"{addr[0]}:{addr[1]}", data=text.splitlines()[0])
        if "M-SEARCH" not in text:
            continue
        reply = (
            "HTTP/1.1 200 OK\r\n"
            "CACHE-CONTROL: max-age=120\r\n"
            f"DATE: {datetime.now(timezone.utc).strftime('%a, %d %b %Y %H:%M:%S GMT')}\r\n"
            "EXT:\r\n"
            f"LOCATION: http://{advertise_ip}:{http_port}/rootDesc.xml\r\n"
            "SERVER: Linux/6.0 UPnP/1.1 SanctuaryFakeIGD/1.0\r\n"
            f"ST: {IGD_TYPE}\r\n"
            f"USN: uuid:2fac1234-31f8-11b4-a222-08002b34c003::{IGD_TYPE}\r\n"
            "\r\n"
        ).encode()
        sock.sendto(reply, addr)
    sock.close()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--http-port", type=int, default=38080)
    parser.add_argument("--seconds", type=float, default=10)
    parser.add_argument("--record", required=True)
    parser.add_argument("--add-multicast-route", action="store_true")
    # The IGD's LAN address, as a real router advertises. Default loopback for a local run.
    parser.add_argument("--advertise-ip", default="127.0.0.1")
    parser.add_argument("--control-url", default="/ctl/ip",
                        help="value placed in the WANIP controlURL (absolute URLs test confinement)")
    parser.add_argument("--stale-client", default="",
                        help="pre-create this internal client for every --stale-ports entry")
    parser.add_argument("--stale-ports", default="",
                        help="comma-separated port:PROTO entries to pre-create")
    parser.add_argument("--fail-add-first", type=int, default=0,
                        help="refuse this many AddPortMapping calls (UPnP retry test)")
    parser.add_argument("--fail-external-after", type=int, default=-1,
                        help="answer N GetExternalIPAddress calls, then fail (-1 always answers)")
    args = parser.parse_args()

    if args.add_multicast_route:
        add_multicast_route()
    recorder = Recorder(args.record)
    stop = threading.Event()
    server = Server(("0.0.0.0", args.http_port), Handler)
    server.recorder = recorder
    server.control_url = args.control_url
    server.mappings = {}
    server.conflict_mode = bool(args.stale_client)
    server.fail_add_first = args.fail_add_first
    server.fail_external_after = args.fail_external_after
    if args.stale_client and args.stale_ports:
        for item in args.stale_ports.split(","):
            port, proto = item.split(":", 1)
            server.mappings[(port.strip(), proto.strip().upper())] = {
                "client": args.stale_client,
                "port": port.strip(),
            }
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        threading.Thread(target=ssdp_loop,
                         args=(recorder, stop, args.http_port, args.advertise_ip),
                         daemon=True).start()
        time.sleep(args.seconds)
    finally:
        stop.set()
        server.shutdown()
        server.server_close()
        summary = recorder.summary()
        print(json.dumps(summary), flush=True)
        with open(args.record + ".summary", "w", encoding="utf-8") as out:
            json.dump(summary, out)


if __name__ == "__main__":
    main()
