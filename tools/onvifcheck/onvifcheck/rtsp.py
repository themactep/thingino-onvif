"""A small RTSP client for the streaming tests: a whole OPTIONS, DESCRIBE,
SETUP, PLAY, TEARDOWN session over TCP (interleaved) or UDP, with the Digest
and Basic variants clients send, and an RTP reader that names the H.264 and
H.265 NAL units it sees. Nothing is decoded or saved."""
from __future__ import annotations

import base64
import hashlib
import os
import re
import select
import socket
import time
from dataclasses import dataclass, field
from urllib.parse import urlsplit, urlunsplit


@dataclass
class Reply:
    status: int = 0
    reason: str = ""
    headers: dict = field(default_factory=dict)
    body: str = ""
    error: str = ""

    def h(self, name, default=""):
        v = self.headers.get(name.lower())
        return v[0] if v else default

    def __str__(self):
        return self.error or f"{self.status} {self.reason}".strip()


def clean_url(uri: str) -> tuple[str, str, str, str, int]:
    """(url without credentials, user, password, host, port)."""
    u = urlsplit(uri)
    host, port = u.hostname or "", u.port or 554
    netloc = f"{host}:{u.port}" if u.port else host
    return (urlunsplit((u.scheme, netloc, u.path, u.query, "")), u.username or "",
            u.password or "", host, port)


def parse_challenge(value: str) -> dict:
    scheme, _, rest = value.partition(" ")
    p = {}
    for m in re.finditer(r'(\w+)=(?:"([^"]*)"|([^,\s]*))', rest):
        p[m.group(1).lower()] = m.group(2) if m.group(2) is not None else m.group(3)
    p["scheme"] = scheme.lower()
    return p


def digest(user, pw, method, uri, chal: dict, *, scheme="Digest", qop=False, algorithm=False,
           realm=None, nonce=None) -> str:
    """An RFC 2617 Digest Authorization value. qop/algorithm add those fields
    even when the challenge did not ask for them, as some clients do."""
    realm = chal.get("realm", "") if realm is None else realm
    nonce = chal.get("nonce", "") if nonce is None else nonce
    ha1 = hashlib.md5(f"{user}:{realm}:{pw}".encode()).hexdigest()
    ha2 = hashlib.md5(f"{method}:{uri}".encode()).hexdigest()
    extra = ""
    if qop:
        nc, cn = "00000001", os.urandom(8).hex()
        resp = hashlib.md5(f"{ha1}:{nonce}:{nc}:{cn}:auth:{ha2}".encode()).hexdigest()
        extra = f', qop=auth, nc={nc}, cnonce="{cn}"'
    else:
        resp = hashlib.md5(f"{ha1}:{nonce}:{ha2}".encode()).hexdigest()
    if algorithm:
        extra += ", algorithm=MD5"
    return (f'{scheme} username="{user}", realm="{realm}", nonce="{nonce}", uri="{uri}", '
            f'response="{resp}"{extra}')


def basic(user, pw) -> str:
    return "Basic " + base64.b64encode(f"{user}:{pw}".encode()).decode()


class Conn:
    """One RTSP connection. request() handles a 401 the way VLC and ffmpeg do:
    take the Digest challenge, answer it, and keep signing later requests
    with the same nonce until the server says it is stale."""

    def __init__(self, host, port=554, timeout=6.0, user="", pw="", ua="onvifcheck"):
        self.host, self.port, self.timeout = host, port, timeout
        self.user, self.pw, self.ua = user, pw, ua
        self.sock = None
        self.buf = b""
        self.cseq = 0
        self.session = ""
        self.session_header = ""
        self.chal: dict | None = None
        self.frames: list = []          # (channel, time, payload) read while waiting for a reply
        self.log: list = []             # (method, url, status, auth-scheme)

    def open(self) -> str:
        try:
            self.sock = socket.create_connection((self.host, self.port), timeout=self.timeout)
            self.sock.settimeout(self.timeout)
            return ""
        except OSError as e:
            return f"connect {self.host}:{self.port}: {e}"

    def close(self):
        if self.sock:
            try:
                self.sock.close()
            except OSError:
                pass
            self.sock = None

    # ------------------------------------------------------------- reading
    def _fill(self) -> bool:
        chunk = self.sock.recv(65536)
        if not chunk:
            return False
        self.buf += chunk
        return True

    def _take_frame(self) -> bool:
        """Pull one '$' interleaved frame off the buffer; False if incomplete."""
        if len(self.buf) < 4:
            return False
        ch, n = self.buf[1], int.from_bytes(self.buf[2:4], "big")
        if len(self.buf) < 4 + n:
            return False
        self.frames.append((ch, time.monotonic(), self.buf[4:4 + n]))
        self.buf = self.buf[4 + n:]
        return True

    def read_reply(self) -> Reply:
        while True:
            while self.buf.startswith(b"$"):
                if not self._take_frame():
                    if not self._fill():
                        return Reply(error="connection closed")
            if self.buf and not self.buf.startswith(b"$"):
                if b"\r\n\r\n" in self.buf:
                    break
            if not self._fill():
                return Reply(error="connection closed")
        head, _, rest = self.buf.partition(b"\r\n\r\n")
        lines = head.decode("utf-8", "replace").split("\r\n")
        rep = Reply()
        m = re.match(r"RTSP/1\.0 (\d+) ?(.*)", lines[0])
        if not m:
            self.buf = rest
            return Reply(error=f"bad status line: {lines[0][:80]!r}")
        rep.status, rep.reason = int(m.group(1)), m.group(2)
        for ln in lines[1:]:
            k, _, v = ln.partition(":")
            rep.headers.setdefault(k.strip().lower(), []).append(v.strip())
        n = int(rep.h("content-length", "0") or 0)
        while len(rest) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                break
            rest += chunk
        rep.body = rest[:n].decode("utf-8", "replace")
        self.buf = rest[n:]
        return rep

    def read_frames(self, seconds: float) -> None:
        end = time.monotonic() + seconds
        self.sock.settimeout(0.5)
        try:
            while time.monotonic() < end:
                while self.buf.startswith(b"$") and self._take_frame():
                    pass
                if self.buf and not self.buf.startswith(b"$"):
                    # an unsolicited message (a server request): drop it
                    i = self.buf.find(b"$")
                    self.buf = self.buf[i:] if i >= 0 else b""
                try:
                    if not self._fill():
                        return
                except socket.timeout:
                    continue
        finally:
            self.sock.settimeout(self.timeout)

    # ------------------------------------------------------------- writing
    def send(self, method, url, headers=(), auth=None, auth_name="Authorization",
             cseq_name="CSeq") -> Reply:
        """auth_name/cseq_name: the header names as written (RTSP header names
        are case-insensitive, RFC 2326 4.2 via RFC 2616 4.2)."""
        self.cseq += 1
        req = f"{method} {url} RTSP/1.0\r\n{cseq_name}: {self.cseq}\r\nUser-Agent: {self.ua}\r\n"
        if self.session and method not in ("OPTIONS", "DESCRIBE"):
            req += f"Session: {self.session}\r\n"
        for k, v in headers:
            req += f"{k}: {v}\r\n"
        if auth:
            req += f"{auth_name}: {auth}\r\n"
        try:
            self.sock.sendall((req + "\r\n").encode())
            rep = self.read_reply()
        except OSError as e:
            rep = Reply(error=f"{type(e).__name__}: {e}")
        self.log.append((method, url, str(rep), (auth or "").split(" ", 1)[0]))
        return rep

    def request(self, method, url, headers=(), sign_uri=None) -> Reply:
        """Send, answering a Digest (or, failing that, Basic) challenge once.
        sign_uri: the uri to sign, when a client signs another than the request's."""
        uri = sign_uri or url
        auth = digest(self.user, self.pw, method, uri, self.chal) if self.chal else None
        rep = self.send(method, url, headers, auth)
        if rep.status == 401 and self.user:
            chals = [parse_challenge(v) for v in rep.headers.get("www-authenticate", [])]
            dig = next((c for c in chals if c["scheme"] == "digest"), None)
            if dig:
                self.chal = dig
                rep = self.send(method, url, headers, digest(self.user, self.pw, method, uri, dig))
            elif any(c["scheme"] == "basic" for c in chals):
                rep = self.send(method, url, headers, basic(self.user, self.pw))
        if rep.status == 200 and method == "SETUP" and rep.h("session"):
            self.session_header = rep.h("session")
            self.session = self.session_header.split(";")[0].strip()
        return rep


# ----------------------------------------------------------------- SDP
@dataclass
class Track:
    kind: str
    codec: str
    pt: int
    control: str
    url: str = ""
    fmtp: str = ""


def tracks(sdp: str, base: str) -> list[Track]:
    out, cur, session_ctl = [], None, ""
    for line in sdp.splitlines():
        if line.startswith("m="):
            parts = line[2:].split()
            cur = Track(parts[0], "", int(parts[3]) if len(parts) > 3 and parts[3].isdigit() else -1, "")
            out.append(cur)
        elif line.startswith("a=control:"):
            if cur:
                cur.control = line[10:].strip()
            else:
                session_ctl = line[10:].strip()
        elif line.startswith("a=rtpmap:") and cur and not cur.codec:
            cur.codec = line.split(None, 1)[1].strip() if " " in line else ""
        elif line.startswith("a=fmtp:") and cur and not cur.fmtp:
            cur.fmtp = line.split(None, 1)[1].strip() if " " in line else ""
    if session_ctl and session_ctl != "*":
        base = session_ctl if "://" in session_ctl else base.rstrip("/") + "/" + session_ctl
    for t in out:
        c = t.control
        if not c or c == "*":
            t.url = base
        elif "://" in c:
            t.url = c
        else:
            t.url = base + ("" if base.endswith("/") else "/") + c
    return out


def content_base(rep: Reply, url: str) -> str:
    return rep.h("content-base") or rep.h("content-location") or url


# ----------------------------------------------------------------- RTP
H264_NAMES = {1: "slice", 5: "IDR", 6: "SEI", 7: "SPS", 8: "PPS", 9: "AUD"}
H265_NAMES = {1: "slice", 19: "IDR", 20: "IDR", 21: "CRA", 32: "VPS", 33: "SPS", 34: "PPS", 39: "SEI"}


def rtp_payload(pkt: bytes):
    """(payload type, marker, payload) or None."""
    if len(pkt) < 12 or pkt[0] >> 6 != 2:
        return None
    cc, ext = pkt[0] & 0x0F, pkt[0] & 0x10
    off = 12 + 4 * cc
    if ext and len(pkt) >= off + 4:
        off += 4 + 4 * int.from_bytes(pkt[off + 2:off + 4], "big")
    end = len(pkt)
    if pkt[0] & 0x20 and end > off:
        end -= pkt[-1]
    return pkt[1] & 0x7F, bool(pkt[1] & 0x80), pkt[off:end]


def nal_types(codec: str, pl: bytes) -> list[int]:
    """NAL unit types that start in this payload (FU continuations excluded)."""
    if not pl:
        return []
    if codec.upper().startswith("H265"):
        t = (pl[0] >> 1) & 0x3F
        if t == 49 and len(pl) > 2:
            return [pl[2] & 0x3F] if pl[2] & 0x80 else []
        if t == 48:
            out, i = [], 2
            while i + 2 < len(pl):
                n = int.from_bytes(pl[i:i + 2], "big")
                if i + 2 < len(pl):
                    out.append((pl[i + 2] >> 1) & 0x3F)
                i += 2 + n
            return out
        return [t]
    t = pl[0] & 0x1F
    if t == 28 and len(pl) > 1:
        return [pl[1] & 0x1F] if pl[1] & 0x80 else []
    if t == 24:
        out, i = [], 1
        while i + 2 < len(pl):
            n = int.from_bytes(pl[i:i + 2], "big")
            if i + 2 < len(pl):
                out.append(pl[i + 2] & 0x1F)
            i += 2 + n
        return out
    return [t]


@dataclass
class Stats:
    packets: int = 0
    bytes: int = 0
    first: float = 0.0
    nals: dict = field(default_factory=dict)
    first_idr: float = 0.0
    bad: int = 0


def tally(stats: Stats, codec: str, pkt: bytes, t: float, t0: float, video: bool):
    p = rtp_payload(pkt)
    if not p:
        stats.bad += 1
        return
    stats.packets += 1
    stats.bytes += len(pkt)
    if not stats.first:
        stats.first = t - t0
    if video:
        for n in nal_types(codec, p[2]):
            stats.nals[n] = stats.nals.get(n, 0) + 1
            if not stats.first_idr and n in ((19, 20) if codec.upper().startswith("H265") else (5,)):
                stats.first_idr = t - t0


def udp_pair():
    """Two bound UDP sockets on an even/odd port pair."""
    for _ in range(20):
        a = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        a.bind(("", 0))
        port = a.getsockname()[1]
        if port % 2:
            a.close()
            continue
        b = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            b.bind(("", port + 1))
        except OSError:
            a.close()
            b.close()
            continue
        return a, b
    raise OSError("no free even/odd UDP port pair")


def read_udp(socks, seconds: float):
    """[(sock index, time, datagram)] for `seconds`."""
    out, end = [], time.monotonic() + seconds
    while time.monotonic() < end:
        r, _, _ = select.select(socks, [], [], 0.5)
        for s in r:
            try:
                data = s.recv(65536)
            except OSError:
                continue
            out.append((socks.index(s), time.monotonic(), data))
    return out
