#!/usr/bin/env python3
"""relaylog.py -- a logging TCP relay for RTSP and ONVIF (HTTP) clients.

Point a client (an NVR, a VMS, a player) at this host instead of the camera:
every connection is passed through to the camera unchanged, and the text of
each RTSP or HTTP message in both directions is written to a log, so the
client's exact requests (header names, Authorization forms, the order of
methods) can be read afterwards. RTSP interleaved data ('$' frames) is passed
through and only counted.

  relaylog.py --log FILE --map 8554=<camera-ip>:554/rtsp --map 8081=<camera-ip>:80/http
  relaylog.py --log FILE --map 8554=front-door:554/rtsp     # a camera name, looked up through cam

A HOST that is not an address is looked up once, at start, through cam
(onvifcheck/camfleet.py: the MAC-checked current address); a name cam does not
know is used as a host name. A unit that moves while the relay runs is not
followed: restart the relay.

Privacy: a Basic Authorization value is replaced in the log by the user name
it carries; Digest answers are logged as sent (they hold no password, but a
camera may accept one for its nonce window). The log holds addresses and user
names: keep it private, never in a repository.
Standard library only.
"""
from __future__ import annotations

import argparse
import asyncio
import base64
import ipaddress
import itertools
import re
import socket
import sys
import time
import os

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))  # the repo root
from onvifcheck.camfleet import CamLookupError, cam_lookup  # noqa: E402

CONN_IDS = itertools.count(1)
BASIC = re.compile(rb"(?im)^((?:proxy-)?authorization:[ \t]*basic[ \t]+)([A-Za-z0-9+/=]+)")


def redact(text: bytes) -> bytes:
    def sub(m):
        try:
            user = base64.b64decode(m.group(2)).split(b":", 1)[0]
        except Exception:  # noqa: BLE001
            user = b"?"
        return m.group(1) + b"<redacted; user " + user + b">"
    return BASIC.sub(sub, text)


class Log:
    def __init__(self, path):
        self.f = open(path, "a", encoding="utf-8", buffering=1)

    def write(self, cid, tag, text):
        ts = time.strftime("%H:%M:%S") + f".{int(time.time() * 1000) % 1000:03d}"
        body = text if text.endswith("\n") else text + "\n"
        self.f.write(f"--- {ts} #{cid} {tag}\n{body}")
        sys.stdout.write(f"{ts} #{cid} {tag}: {text.splitlines()[0] if text else ''}\n")
        sys.stdout.flush()


class Parser:
    """Splits one direction's byte stream into messages for the log."""

    def __init__(self, mode, log, cid, tag):
        self.mode, self.log, self.cid, self.tag = mode, log, cid, tag
        self.buf = b""
        self.frames = 0
        self.frame_bytes = 0

    def feed(self, data):
        self.buf += data
        if self.mode == "raw":
            self.log.write(self.cid, self.tag, redact(self.buf[:4000]).decode("utf-8", "replace"))
            self.buf = b""
            return
        while self.buf:
            if self.mode == "rtsp" and self.buf[:1] == b"$":
                if len(self.buf) < 4:
                    return
                n = int.from_bytes(self.buf[2:4], "big")
                if len(self.buf) < 4 + n:
                    return
                self.frames += 1
                self.frame_bytes += n
                self.buf = self.buf[4 + n:]
                continue
            end = self.buf.find(b"\r\n\r\n")
            if end < 0:
                if len(self.buf) > 65536:
                    self.log.write(self.cid, self.tag + " (unparsed)", redact(self.buf[:2000]).decode("utf-8", "replace"))
                    self.buf = b""
                return
            head = self.buf[:end + 4]
            m = re.search(rb"(?im)^content-length:[ \t]*(\d+)", head)
            n = int(m.group(1)) if m else 0
            chunked = re.search(rb"(?im)^transfer-encoding:[ \t]*chunked", head)
            if chunked:
                # log what has arrived of a chunked body and resync on the next message
                body, self.buf = self.buf[end + 4:], b""
            else:
                if len(self.buf) < end + 4 + n:
                    return
                body, self.buf = self.buf[end + 4:end + 4 + n], self.buf[end + 4 + n:]
            text = redact(head + body[:6000])
            self.log.write(self.cid, self.tag, text.decode("utf-8", "replace").rstrip("\r\n"))

    def summary(self):
        return f"{self.frames} interleaved frames, {self.frame_bytes} bytes" if self.frames else ""


async def pump(reader, writer, parser):
    try:
        while True:
            data = await reader.read(65536)
            if not data:
                break
            parser.feed(data)
            writer.write(data)
            await writer.drain()
    except (ConnectionError, asyncio.IncompleteReadError):
        pass
    finally:
        try:
            writer.close()
        except Exception:  # noqa: BLE001
            pass


def handler(log, host, port, mode, lport):
    async def handle(creader, cwriter):
        cid = next(CONN_IDS)
        peer = cwriter.get_extra_info("peername")
        log.write(cid, "open", f"client {peer[0]}:{peer[1]} -> :{lport} -> {host}:{port} ({mode})")
        try:
            sreader, swriter = await asyncio.wait_for(asyncio.open_connection(host, port), 10)
        except (OSError, asyncio.TimeoutError) as e:
            log.write(cid, "error", f"connect {host}:{port}: {e}")
            cwriter.close()
            return
        c2s = Parser(mode, log, cid, "client>camera")
        s2c = Parser(mode, log, cid, "camera>client")
        await asyncio.gather(pump(creader, swriter, c2s), pump(sreader, cwriter, s2c))
        extra = "; ".join(x for x in (c2s.summary() and "client " + c2s.summary(),
                                      s2c.summary() and "camera " + s2c.summary()) if x)
        log.write(cid, "close", extra or "closed")
    return handle


async def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--log", required=True, help="log file (appended)")
    ap.add_argument("--bind", default="0.0.0.0")
    ap.add_argument("--map", action="append", required=True,
                    help="LPORT=HOST:PORT/MODE, MODE rtsp, http or raw; HOST an address, a host name "
                         "or a unit name (looked up through cam)")
    ap.add_argument("--no-cam", action="store_true", help="do not look HOST up through cam")
    a = ap.parse_args()
    maps, resolved = [], {}
    for m in a.map:
        mm = re.fullmatch(r"(\d+)=([^:]+):(\d+)/(rtsp|http|raw)", m)
        if not mm:
            ap.error(f"bad --map {m}")
        lport, host, port, mode = int(mm[1]), mm[2], int(mm[3]), mm[4]
        label = host
        try:
            ipaddress.ip_address(host)
        except ValueError:
            if not a.no_cam:
                if host not in resolved:
                    try:
                        resolved[host] = cam_lookup(host)
                    except CamLookupError as e:
                        ap.error(str(e))
                if resolved[host]:
                    ip, _, unit = resolved[host]
                    host, label = ip, f"{unit}@{ip}"
            if host == label:
                try:
                    socket.getaddrinfo(host, port)
                except socket.gaierror:
                    ap.error(f"{host!r} is not a unit cam knows and not a host name that resolves")
        maps.append((lport, host, port, mode, label))
    log = Log(a.log)
    servers = []
    for lport, host, port, mode, label in maps:
        servers.append(await asyncio.start_server(handler(log, host, port, mode, lport), a.bind, lport))
        log.write(0, "listen", f"{a.bind}:{lport} -> {label}:{port} ({mode})")
    await asyncio.gather(*(s.serve_forever() for s in servers))


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
