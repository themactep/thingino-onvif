"""RTSP streaming tests: what a recorder does after GetStreamUri. X-MEDIA-URI
stops at DESCRIBE; these SETUP every track, PLAY, read RTP, keep the session
alive and TEARDOWN, over TCP and UDP, and try the Authorization forms clients
send (Digest variants, Basic, a reused or aged nonce).

Written for a field report (VLC played, Blue Iris refused) against raptor's RTSP server (compy), 2026-12-09:
VLC played the stream and Blue Iris said "check port/user/password". The tests
name no client: they cover the ways a client can differ from VLC."""
from __future__ import annotations

import time

from . import rtsp
from .core import test

HOLD = 4.0          # seconds of RTP read per PLAY
AGE_HOLD = 75.0     # X-RTSP-NONCE-AGE: past compy's 60 s nonce window
KEEPALIVE = 15.0


def _uris(r):
    """{profile token: stream URI}, from X-MEDIA-URI or asked again."""
    have = r.d.get("stream_uris") or {}
    if have:
        return have
    out = {}
    for p in r.d.get("profiles") or []:
        rep = r.call("media", "GetStreamUri",
                     "<StreamSetup><tt:Stream>RTP-Unicast</tt:Stream><tt:Transport><tt:Protocol>RTSP</tt:Protocol>"
                     f"</tt:Transport></StreamSetup><ProfileToken>{p['token']}</ProfileToken>")
        uri = rep.t("trt:MediaUri/tt:Uri", "") if rep.ok else ""
        if uri:
            out[p["token"]] = uri
    if not out:
        r.fail("no stream URI from GetStreamUri")
    r.d["stream_uris"] = out
    return out


def _conn(r, uri, **kw):
    url, u, p, host, port = rtsp.clean_url(uri)
    c = rtsp.Conn(host, port, user=u or r.ctx.user, pw=p or r.ctx.password, **kw)
    err = c.open()
    if err:
        r.fail(err)
    return c, url


def _play(r, tag, uri, transport="tcp", video_only=False, hold=HOLD):
    """One whole session; checks each step and the RTP that arrives.
    Returns (conn, base url, tracks, {track index: Stats}) or None."""
    c, url = _conn(r, uri)
    socks = []
    try:
        d = c.request("DESCRIBE", url, [("Accept", "application/sdp")])
        if not r.check(d.status == 200, f"{tag}: DESCRIBE -> {d}"):
            return None
        base = rtsp.content_base(d, url)
        trs = rtsp.tracks(d.body, base)
        if video_only:
            trs = [t for t in trs if t.kind == "video"][:1]
        if not r.check(trs, f"{tag}: the SDP has no media"):
            return None
        for i, t in enumerate(trs):
            if transport == "tcp":
                tr = f"RTP/AVP/TCP;unicast;interleaved={2 * i}-{2 * i + 1}"
            else:
                a, b = rtsp.udp_pair()
                socks += [a, b]
                p0 = a.getsockname()[1]
                tr = f"RTP/AVP;unicast;client_port={p0}-{p0 + 1}"
            s = c.request("SETUP", t.url, [("Transport", tr)])
            if not r.check(s.status == 200, f"{tag}: SETUP {t.kind} ({t.url.split('/', 3)[-1]}) -> {s}"):
                return None
            if transport == "udp":
                r.info(f"{tag}: {t.kind} Transport {s.h('transport')}")
        r.info(f"{tag}: Session {c.session} ({_timeout(c)})")
        t0 = time.monotonic()
        pl = c.request("PLAY", base, [("Range", "npt=0.000-")])
        if not r.check(pl.status == 200, f"{tag}: PLAY -> {pl}"):
            return None
        stats = {i: rtsp.Stats() for i in range(len(trs))}
        if transport == "tcp":
            c.read_frames(hold)
            for ch, t, pkt in c.frames:
                if ch % 2 == 0 and ch // 2 in stats:
                    tk = trs[ch // 2]
                    rtsp.tally(stats[ch // 2], tk.codec, pkt, t, t0, tk.kind == "video")
            c.frames.clear()
        else:
            for si, t, pkt in rtsp.read_udp(socks, hold):
                if si % 2 == 0:
                    tk = trs[si // 2]
                    rtsp.tally(stats[si // 2], tk.codec, pkt, t, t0, tk.kind == "video")
        return c, base, trs, stats
    finally:
        for s in socks:
            s.close()


def _timeout(c):
    t = [x.split("=", 1)[1] for x in c.session_header.split(";")[1:] if x.strip().startswith("timeout=")]
    return f"timeout {t[0]} s" if t else "no timeout given"


def _judge(r, tag, trs, stats, hold=HOLD):
    for i, t in enumerate(trs):
        s = stats[i]
        if t.kind == "video":
            if not r.check(s.packets, f"{tag}: no video RTP in {hold:.0f} s"):
                continue
            names = rtsp.H265_NAMES if t.codec.upper().startswith("H265") else rtsp.H264_NAMES
            seen = ", ".join(f"{names.get(k, k)} {v}" for k, v in sorted(s.nals.items()))
            sprop = "sprop-parameter-sets" in t.fmtp or "sprop-sps" in t.fmtp
            r.info(f"{tag}: video {t.codec} {s.packets} packets, {s.bytes * 8 / hold / 1000:.0f} kb/s, "
                   f"first after {s.first * 1000:.0f} ms, first IDR after "
                   f"{s.first_idr * 1000:.0f} ms; NAL {seen}; parameter sets in SDP: {'yes' if sprop else 'no'}")
            r.check(s.first_idr, f"{tag}: no IDR in {hold:.0f} s (a client waits for one before it shows a picture)",
                    else_warn=True)
            ps = (32, 33, 34) if t.codec.upper().startswith("H265") else (7, 8)
            r.check(sprop or all(k in s.nals for k in ps),
                    f"{tag}: no parameter sets in the SDP or the stream", else_warn=True)
        else:
            r.check(s.packets, f"{tag}: {t.kind} {t.codec} set up, no RTP in {hold:.0f} s", else_warn=True)
            if s.packets:
                r.info(f"{tag}: {t.kind} {t.codec} {s.packets} packets")
        if s.bad:
            r.warn(f"{tag}: {s.bad} {t.kind} packets that are not RTP v2")


@test("X-RTSP-OPTIONS", "OPTIONS answers without credentials and lists the methods", "rtsp",
      needs=("svc.media",), profiles=("S",), ref="RFC 2326 10.1; ONVIF Streaming 5.2.1")
def t_options(r):
    uri = next(iter(_uris(r).values()))
    c, url = _conn(r, uri)
    try:
        o = c.send("OPTIONS", url)
        r.info(f"OPTIONS without credentials -> {o}; Public: {o.h('public')}; Server: {o.h('server') or '-'}")
        r.check(o.status in (200, 401), f"OPTIONS -> {o}")
        if o.status == 401:
            r.warn("OPTIONS needs credentials (a client that probes with OPTIONS before it has them sees a 401)")
            o = c.request("OPTIONS", url)
        pub = {m.strip().upper() for m in o.h("public").split(",")}
        for m in ("DESCRIBE", "SETUP", "PLAY", "TEARDOWN"):
            r.check(m in pub, f"Public lacks {m}")
        r.check("GET_PARAMETER" in pub or "OPTIONS" in pub,
                "Public lists neither GET_PARAMETER nor OPTIONS (no keepalive method)", else_warn=True)
    finally:
        c.close()


@test("X-RTSP-PLAY-TCP", "Every profile streams over RTSP/TCP: SETUP every track, PLAY, keepalive, TEARDOWN",
      "rtsp", needs=("svc.media",), profiles=("S",), ref="ONVIF Streaming 5.1.1; RTSS-1-1-43")
def t_play_tcp(r):
    for tok, uri in _uris(r).items():
        res = _play(r, tok, uri, "tcp")
        if not res:
            continue
        c, base, trs, stats = res
        try:
            _judge(r, tok, trs, stats)
            g = c.request("GET_PARAMETER", base)
            r.check(g.status == 200, f"{tok}: GET_PARAMETER keepalive -> {g}", else_warn=True)
            o = c.request("OPTIONS", base)
            r.check(o.status == 200, f"{tok}: OPTIONS keepalive with Session -> {o}", else_warn=True)
            t = c.request("TEARDOWN", base)
            r.check(t.status == 200, f"{tok}: TEARDOWN -> {t}", else_warn=True)
            r.info(f"{tok}: " + "; ".join(f"{m} {st}" for m, _, st, _ in c.log))
        finally:
            c.close()


@test("X-RTSP-VIDEO-ONLY", "The main profile streams with only its video track set up", "rtsp",
      needs=("svc.media",), profiles=("S",), ref="RFC 2326 C.1.1 (a client may set up a subset)")
def t_video_only(r):
    tok, uri = next(iter(_uris(r).items()))
    res = _play(r, tok, uri, "tcp", video_only=True)
    if res:
        c, base, trs, stats = res
        _judge(r, tok, trs, stats)
        c.request("TEARDOWN", base)
        c.close()


@test("X-RTSP-PLAY-UDP", "The main profile streams over RTP/UDP", "rtsp",
      needs=("svc.media",), profiles=("S",), ref="ONVIF Streaming 5.1.1")
def t_play_udp(r):
    tok, uri = next(iter(_uris(r).items()))
    res = _play(r, tok, uri, "udp")
    if not res:
        return
    c, base, trs, stats = res
    try:
        if not any(s.packets for s in stats.values()):
            r.warn(f"{tok}: PLAY over UDP answered, no RTP arrived in {HOLD:.0f} s "
                   "(a firewall between this host and the camera blocks it too)")
        else:
            _judge(r, tok, trs, stats)
        c.request("TEARDOWN", base)
    finally:
        c.close()


def _variant(r, uri, name, build, expect=True, **names):
    """One DESCRIBE on a fresh connection. build(conn, url, challenge) returns
    (request url, Authorization value); names: auth_name/cseq_name for the
    answer. Returns the reply."""
    c, url = _conn(r, uri)
    try:
        first = c.send("DESCRIBE", url, [("Accept", "application/sdp")])
        chal = next((rtsp.parse_challenge(v) for v in first.headers.get("www-authenticate", [])
                     if v.lower().startswith("digest")), {})
        req_url, auth = build(c, url, chal)
        rep = c.send("DESCRIBE", req_url, [("Accept", "application/sdp")], auth, **names)
        if rep.status == 200 and names.get("cseq_name"):
            got = rep.h("cseq")
            r.check(got == str(c.cseq), f"{name}: reply CSeq {got or 'missing'}, sent {c.cseq}", else_warn=True)
        ok = rep.status == 200
        stale = "stale" in " ".join(rep.headers.get("www-authenticate", [])).lower()
        line = f"{name}: {rep}{' (stale=true)' if stale else ''}"
        if expect is None:
            r.info(line)
        elif expect:
            r.check(ok, line, else_warn=True) and r.info(line)
        else:
            r.check(not ok, line + " (should be refused)") and r.info(line)
        return rep, chal
    finally:
        c.close()


@test("X-RTSP-AUTH-FORMS", "The Authorization forms clients send are accepted (Digest variants, Basic)",
      "rtsp", needs=("svc.media",), profiles=("S",),
      ref="RFC 2617 3.2.2 and 2; RFC 2326 D.1; ONVIF Streaming 5.2.1.1 (Digest)")
def t_auth_forms(r):
    tok, uri = next(iter(_uris(r).items()))
    url0, u, p, host, port = rtsp.clean_url(uri)
    user, pw = u or r.ctx.user, p or r.ctx.password
    path = "/" + url0.split("/", 3)[3] if url0.count("/") >= 3 else "/"
    if f":{port}/" in url0:
        other = url0.replace(f":{port}/", "/", 1)
    else:
        other = url0.replace(f"{host}/", f"{host}:{port}/", 1)
    slash = url0.rstrip("/") + "/"
    withcred = url0.replace("rtsp://", f"rtsp://{user}:{pw}@", 1)

    def dg(**kw):
        return lambda c, url, ch: (url, rtsp.digest(user, pw, "DESCRIBE", url, ch, **kw))

    rep, chal = _variant(r, uri, "Digest, uri = the request URL (VLC, ffmpeg)", dg())
    if rep.status != 200:
        r.fail(f"the plain Digest answer is refused: {rep}; the rest would say nothing")
    r.info(f"challenge: {', '.join(k + '=' + v for k, v in chal.items() if k != 'nonce')}; "
           f"nonce {len(chal.get('nonce', ''))} chars")
    _variant(r, uri, "Digest, uri = the path only", lambda c, url, ch: (url, rtsp.digest(user, pw, "DESCRIBE", path, ch)))
    _variant(r, uri, f"request URL {other.split('/')[2]} (port written the other way)",
             lambda c, url, ch: (other, rtsp.digest(user, pw, "DESCRIBE", other, ch)))
    _variant(r, uri, "request URL with a trailing slash",
             lambda c, url, ch: (slash, rtsp.digest(user, pw, "DESCRIBE", slash, ch)))
    _variant(r, uri, "credentials inside the request URL",
             lambda c, url, ch: (withcred, rtsp.digest(user, pw, "DESCRIBE", withcred, ch)), expect=None)
    _variant(r, uri, "scheme written 'digest'", dg(scheme="digest"))
    _variant(r, uri, "qop=auth, nc, cnonce added (not offered)", dg(qop=True))
    _variant(r, uri, "algorithm=MD5 added", dg(algorithm=True))
    for hn in ("authorization", "AUTHORIZATION"):
        _variant(r, uri, f"header name written '{hn}'", dg(), auth_name=hn)
    for cn in ("Cseq", "cseq"):
        _variant(r, uri, f"CSeq written '{cn}'", dg(), cseq_name=cn)
    _variant(r, uri, "nonce from the previous connection (a reconnect)",
             lambda c, url, ch: (url, rtsp.digest(user, pw, "DESCRIBE", url, chal)))
    _variant(r, uri, "Basic after the challenge (a Basic-only client)",
             lambda c, url, ch: (url, rtsp.basic(user, pw)), expect=None)
    _variant(r, uri, "wrong password", lambda c, url, ch: (url, rtsp.digest(user, pw + "x", "DESCRIBE", url, ch)),
             expect=False)
    # Basic sent first, with no challenge yet, on its own connection
    c, url = _conn(r, uri)
    try:
        b = c.send("DESCRIBE", url, [("Accept", "application/sdp")], rtsp.basic(user, pw))
        r.info(f"Basic sent first, no challenge yet: {b}; offers "
               f"{', '.join(v.split(' ')[0] for v in b.headers.get('www-authenticate', [])) or '-'}")
    finally:
        c.close()


@test("X-RTSP-NONCE-AGE", f"A playing session survives {AGE_HOLD:.0f} s of keepalives signed with its first nonce",
      "rtsp", needs=("svc.media",), profiles=("S",), ref="RFC 2617 3.2.1 (stale); RFC 2326 12.37 (Session timeout)")
def t_nonce_age(r):
    tok, uri = next(iter(_uris(r).items()))
    res = _play(r, tok, uri, "tcp", video_only=True, hold=1.0)
    if not res:
        return
    c, base, trs, _ = res
    first = dict(c.chal or {})
    try:
        if not first:
            r.na("the stream asked for no credentials")
        t0 = time.monotonic()
        buckets, events = [], []
        while time.monotonic() - t0 < AGE_HOLD:
            c.frames.clear()
            c.read_frames(KEEPALIVE)
            buckets.append(sum(1 for ch, _, _ in c.frames if ch == 0))
            c.frames.clear()
            auth = rtsp.digest(c.user, c.pw, "GET_PARAMETER", base, first)
            g = c.send("GET_PARAMETER", base, (), auth)
            age = time.monotonic() - t0
            www = " ".join(g.headers.get("www-authenticate", []))
            events.append(f"{age:.0f}s {g}{' stale=true' if 'stale' in www.lower() else ''}")
            if g.status == 401:
                r.check("stale" in www.lower(),
                        f"keepalive with the first nonce refused at {age:.0f} s without stale=true "
                        "(the client cannot tell it from a wrong password)", else_warn=True)
                c.chal = None
                g2 = c.request("GET_PARAMETER", base)
                events.append(f"re-signed: {g2}")
                r.check(g2.status == 200, f"re-signed keepalive -> {g2}", else_warn=True)
                first = dict(c.chal or first)
        r.info("keepalives with the first nonce: " + "; ".join(events))
        r.info(f"video packets per {KEEPALIVE:.0f} s: {buckets}")
        r.check(all(buckets), f"the stream stopped during the hold: packets per {KEEPALIVE:.0f} s {buckets}")
        c.request("TEARDOWN", base)
    finally:
        c.close()
