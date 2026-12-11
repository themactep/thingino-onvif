"""Robustness: what a server does with input a well-behaved client never sends.

The callback tests (X-EVENT-CB-*) subscribe with consumer addresses the event
server cannot or should not use, and end any subscription the camera accepts
at once; they run by default with the other event subscriptions. The
malformed-request tests (X-AUTH-4, X-PARSE-1) send broken security headers and
broken XML; a fragile server may not survive them, so they run only with
--allow-robust. A crash shows as no answer, or as the web server's 502 for a
CGI that died."""
from __future__ import annotations

import base64
import hashlib
import socket
import threading
import time
import uuid

from .core import ROBUST, SESSION, test
from .soap import NS
from .t_events import _local_ip_towards, _sub_call

GATEWAY = (502, 503, 504)


class _Listener:
    """A TCP listener on this host's address towards the camera: keeps the
    first bytes of each connection (a TLS ClientHello starts 0x16 0x03; a plain
    HTTP request starts with its method)."""

    def __init__(self, camera_host):
        self.ip = _local_ip_towards(camera_host)
        self.sock = socket.socket()
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind((self.ip, 0))
        self.sock.listen(8)
        self.sock.settimeout(0.5)
        self.port = self.sock.getsockname()[1]
        self.got: list[bytes] = []
        self._stop = False
        self._th = threading.Thread(target=self._run, daemon=True)
        self._th.start()

    def _run(self):
        while not self._stop:
            try:
                c, _ = self.sock.accept()
            except OSError:
                continue
            c.settimeout(3)
            try:
                self.got.append(c.recv(4096))
            except OSError:
                self.got.append(b"")
            finally:
                c.close()

    def wait(self, seconds):
        t0 = time.monotonic()
        while not self.got and time.monotonic() - t0 < seconds:
            time.sleep(0.2)
        return self.got

    def close(self):
        self._stop = True
        self._th.join(2)
        self.sock.close()


def _subscribe(r, consumer, xml_address=None):
    """wsnt:Subscribe with consumer as the ConsumerReference address (xml_address,
    when given, is put in the XML as it is: character references included)."""
    ev = r.c.url("events")
    hdr = (r.c.security_header() + f'<wsa:Action xmlns:wsa="{NS["wsa"]}">'
           "http://docs.oasis-open.org/wsn/bw-2/NotificationProducer/SubscribeRequest</wsa:Action>"
           f'<wsa:MessageID xmlns:wsa="{NS["wsa"]}">urn:uuid:{uuid.uuid4()}</wsa:MessageID>'
           f'<wsa:To xmlns:wsa="{NS["wsa"]}">{ev}</wsa:To>')
    addr = xml_address if xml_address is not None else consumer
    return r.call(NS["wsnt"], "Subscribe",
                  f'<ConsumerReference><Address xmlns="{NS["wsa"]}">{addr}</Address></ConsumerReference>'
                  '<InitialTerminationTime>PT30S</InitialTerminationTime>', url=ev, header=hdr)


def _end(r, rep):
    """Unsubscribe a subscription the camera accepted."""
    addr = rep.t("wsnt:SubscriptionReference/wsa:Address")
    if addr:
        un = _sub_call(r, addr, "wsnt", "Unsubscribe")
        r.check(un.ok, f"Unsubscribe: {un.why()}", else_warn=True)


def _answered(r, rep, what):
    """No answer, or a gateway error for a CGI that died, is a FAIL."""
    if rep.error and not rep.status:
        r.check(False, f"{what}: no answer ({rep.error})")
        return False
    if rep.status in GATEWAY:
        r.check(False, f"{what}: HTTP {rep.status} (the server process died?)")
        return False
    return True


# ------------------------------------------------------------------ callbacks
@test("X-EVENT-CB-1", "Subscribe with an https callback: refused, or notified over TLS", "events", cat=SESSION,
      needs=("svc.events",), clients=("ha",),
      ref="WS-BaseNotification 1.3 §4.2 (ConsumerReference); HA subscribes with its internal URL, https or not")
def t_cb_https(r):
    lst = _Listener(r.ctx.host)
    try:
        consumer = f"https://{lst.ip}:{lst.port}/onvifcheck"
        rep = _subscribe(r, consumer)
        if not rep.ok:
            r.info(f"refused: {rep.why()}")
            return
        try:
            got = lst.wait(8)
            if not got:
                r.warn("accepted, and nothing reached the https consumer in 8 s")
            elif got[0][:1] == b"\x16":
                r.info("accepted, and the Notify came over TLS")
            else:
                first = got[0].split(b"\r\n", 1)[0][:60].decode("latin-1")
                r.check(False, f"accepted, then sent plain text to the https consumer ({first!r}): "
                               "no notification can arrive, and its content crosses the network unencrypted")
        finally:
            _end(r, rep)
    finally:
        lst.close()


BAD_HOSTS = ["http://127.0.0.1:9/onvifcheck", "http://localhost:9/onvifcheck", "http://[::1]:9/onvifcheck",
             "http://0.0.0.0:9/onvifcheck", "http://224.0.0.251:9/onvifcheck",
             "http://255.255.255.255:9/onvifcheck"]


@test("X-EVENT-CB-2", "Subscribe refuses loopback, unspecified, multicast and broadcast callback hosts", "events",
      cat=SESSION, needs=("svc.events",),
      ref="no ONVIF requirement; a server that posts to such addresses can be turned on itself (SSRF)")
def t_cb_hosts(r):
    accepted = []
    for consumer in BAD_HOSTS:
        rep = _subscribe(r, consumer)
        if rep.ok:
            accepted.append(consumer)
            _end(r, rep)
        elif not _answered(r, rep, consumer):
            continue
    r.check(not accepted, "accepted as a callback: " + ", ".join(accepted), else_warn=True)
    if not accepted:
        r.info(f"all {len(BAD_HOSTS)} refused")


@test("X-EVENT-CB-3", "Subscribe refuses a callback with user information or a line break", "events",
      cat=SESSION, needs=("svc.events",),
      ref="RFC 3986 §3.2.1 (user information); a line break in the address reaches the Notify's request line")
def t_cb_syntax(r):
    rep = _subscribe(r, "http://onvifcheck.invalid@127.0.0.1:9/onvifcheck")
    if rep.ok:
        _end(r, rep)
        r.warn("accepted http://onvifcheck.invalid@127.0.0.1:9/... (the host a check sees may not be the one it posts to)")
    elif _answered(r, rep, "user information"):
        r.info(f"user information refused: {rep.why()}")
    lst = _Listener(r.ctx.host)
    try:
        base = f"http://{lst.ip}:{lst.port}/onvifcheck"
        rep = _subscribe(r, base, xml_address=base + "&#13;&#10;X-Onvifcheck-Injected: 1")
        if not rep.ok:
            if _answered(r, rep, "line break"):
                r.info(f"line break refused: {rep.why()}")
            return
        try:
            got = lst.wait(8)
            injected = any(b"\r\nX-Onvifcheck-Injected: 1" in g for g in got)
            r.check(not injected, "the address's line break reached the Notify request: a header was injected")
            if not injected:
                r.warn("an address with a line break was accepted" + ("" if got else "; nothing arrived in 8 s"))
        finally:
            _end(r, rep)
    finally:
        lst.close()


# ------------------------------------------------------------------ malformed requests
def _token(r, nonce_text=None, password=True, nonce=True):
    """A UsernameToken whose digest no server can match (over the bytes "x"),
    with the given Nonce text; Password or Nonce left out when asked."""
    created = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(time.time() + r.c.time_offset))
    digest = base64.b64encode(hashlib.sha1(b"x" + created.encode() + r.c.password.encode()).digest()).decode()
    nt = base64.b64encode(b"onvifcheck-nonce").decode() if nonce_text is None else nonce_text
    return (f'<wsse:Security xmlns:wsse="{NS["wsse"]}" xmlns:wsu="{NS["wsu"]}"><wsse:UsernameToken>'
            f"<wsse:Username>{r.c.user}</wsse:Username>"
            + (f'<wsse:Password Type="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-username-token-profile-1.0'
               f'#PasswordDigest">{digest}</wsse:Password>' if password else "")
            + (f"<wsse:Nonce>{nt}</wsse:Nonce>" if nonce else "")
            + f"<wsu:Created>{created}</wsu:Created></wsse:UsernameToken></wsse:Security>")


@test("X-AUTH-4", "Malformed UsernameTokens are refused, and the server keeps answering", "device", cat=ROBUST,
      ref="WSS UsernameToken Profile 1.0 §3.1 (Nonce: base64Binary); Core 5.12 (ter:NotAuthorized)")
def t_bad_tokens(r):
    cases = [("a Nonce that is not base64 (one character over)", dict(nonce_text="AAECA")),
             ("a Nonce outside the base64 alphabet", dict(nonce_text="!!!!AAAA")),
             ("an empty Nonce", dict(nonce_text="")),
             ("a Nonce of 1500 bytes", dict(nonce_text="A" * 2000)),
             ("no Nonce", dict(nonce=False)),
             ("no Password", dict(password=False))]
    for what, kw in cases:
        for _ in range(3):
            rep = r.call("device", "GetDeviceInformation", header=_token(r, **kw))
            if not _answered(r, rep, what):
                break
            if rep.ok:
                r.check(False, f"{what}: accepted")
                break
            if rep.status >= 500:
                r.warn(f"{what}: HTTP {rep.status} (a client error is 400 or 401)")
                break
        else:
            r.info(f"{what}: {rep.why()}")
    after = r.call("device", "GetSystemDateAndTime", auth="none")
    r.check(after.ok, f"GetSystemDateAndTime after the malformed tokens: {after.why()}")


def _envelope(body):
    return (f'<?xml version="1.0" encoding="UTF-8"?><s:Envelope xmlns:s="{NS["s"]}"><s:Body>{body}'
            "</s:Body></s:Envelope>")


GSDT = f'<GetSystemDateAndTime xmlns="{NS["tds"]}"/>'
DOCTYPE = ('<?xml version="1.0"?><!DOCTYPE s:Envelope [<!ENTITY a "aaaaaaaaaa">'
           '<!ENTITY b "&a;&a;&a;&a;&a;&a;&a;&a;&a;&a;"><!ENTITY c "&b;&b;&b;&b;&b;&b;&b;&b;&b;&b;">]>'
           f'<s:Envelope xmlns:s="{NS["s"]}"><s:Body><GetSystemDateAndTime xmlns="{NS["tds"]}">&c;'
           "</GetSystemDateAndTime></s:Body></s:Envelope>")
PARSE_CASES = [
    ("an empty body", ""),
    ("only a byte order mark", "﻿"),
    ("not XML", "onvifcheck: this is not XML"),
    ("an envelope cut short", _envelope(GSDT)[:120]),
    ("a DOCTYPE with nested entities", DOCTYPE),
    ("2000 nested elements", _envelope("<a>" * 2000 + GSDT + "</a>" * 2000)),
    ("an element name of 4096 characters", _envelope(f"<{'a' * 4096}/>")),
    ("an out-of-range character reference", _envelope(f'<GetSystemDateAndTime xmlns="{NS["tds"]}">&#x110000;'
                                                       "</GetSystemDateAndTime>")),
]


@test("X-PARSE-1", "Malformed request bodies get an error answer, and the server keeps answering", "device",
      cat=ROBUST, ref="SOAP 1.2 Part 1 §5.4.6 (env:Sender), Part 2 §7.5.2 (HTTP 400 or 500 with a fault)")
def t_bad_xml(r):
    for what, raw in PARSE_CASES:
        rep = r.call("device", "GetSystemDateAndTime", raw=raw, auth="none")
        if not _answered(r, rep, what):
            continue
        if rep.ok:
            r.info(f"{what}: answered as GetSystemDateAndTime")
        elif rep.fault is None and rep.status >= 500:
            r.warn(f"{what}: HTTP {rep.status} without a SOAP fault")
        else:
            r.info(f"{what}: {rep.why()}")
    after = r.call("device", "GetSystemDateAndTime", auth="none")
    r.check(after.ok, f"GetSystemDateAndTime after the malformed bodies: {after.why()}")
