#!/usr/bin/env python3
"""CGI-level tests of the Recording Search service (search_service.c).

Each case runs the built onvif_simple_server once, as uhttpd runs it, over a
record tree made for the run in the layout raptor's rmr writes
(YYYY-MM-DD/[HH/]HH-MM-SS[_tag].mp4, clips/ beside it), each file a small
fragmented MP4 header (H.264 1280x720 at 30 fps, AAC at 16 kHz), named in UTC
(TZ=UTC for the server) and dated by its mtime. Build the server first (make);
set ONVIF_SERVER to its path when it is not at the top of the tree.
"""

from __future__ import annotations

import base64
import calendar
import datetime
import hashlib
import json
import os
import re
import secrets
import shutil
import struct
import sys
import subprocess
import tempfile
import time
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SERVER = Path(os.environ.get("ONVIF_SERVER", ROOT / "onvif_simple_server"))
USER, PASS = "tester", secrets.token_hex(8)
NS = {
    "device_service": "http://www.onvif.org/ver10/device/wsdl",
    "search_service": "http://www.onvif.org/ver10/search/wsdl",
}


def wsse():
    nonce = secrets.token_bytes(16)
    created = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    digest = base64.b64encode(hashlib.sha1(nonce + created.encode() + PASS.encode()).digest()).decode()
    return ('<wsse:Security xmlns:wsse="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-secext-1.0.xsd" '
            'xmlns:wsu="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-utility-1.0.xsd"><wsse:UsernameToken>'
            f'<wsse:Username>{USER}</wsse:Username><wsse:Password Type="http://docs.oasis-open.org/wss/2004/01/'
            f'oasis-200401-wss-username-token-profile-1.0#PasswordDigest">{digest}</wsse:Password>'
            f'<wsse:Nonce>{base64.b64encode(nonce).decode()}</wsse:Nonce><wsu:Created>{created}</wsu:Created>'
            '</wsse:UsernameToken></wsse:Security>')


def envelope(service, op, inner="", auth=True):
    return ('<?xml version="1.0" encoding="UTF-8"?><s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope" '
            f'xmlns:tt="http://www.onvif.org/ver10/schema"><s:Header>{wsse() if auth else ""}</s:Header><s:Body>'
            f'<{op} xmlns="{NS[service]}">{inner}</{op}></s:Body></s:Envelope>')


# ---------------------------------------------------------------- a small fMP4
def box(t, *parts):
    data = b"".join(parts)
    return struct.pack(">I4s", 8 + len(data), t) + data


def full(t, version, flags, *parts):
    return box(t, struct.pack(">I", (version << 24) | flags), *parts)


def trak(track_id, handler, timescale, entry, minf=True):
    tkhd = full(b"tkhd", 0, 3, struct.pack(">IIIII", 0, 0, track_id, 0, 0), b"\0" * 60)
    mdhd = full(b"mdhd", 0, 0, struct.pack(">IIIIHH", 0, 0, timescale, 0, 0x55c4, 0))
    hdlr = full(b"hdlr", 0, 0, struct.pack(">I4s", 0, handler), b"\0" * 12, b"x\0")
    stsd = full(b"stsd", 0, 0, struct.pack(">I", 1), entry)
    if not minf:
        return box(b"trak", tkhd, box(b"mdia", mdhd, hdlr))
    return box(b"trak", tkhd, box(b"mdia", mdhd, hdlr, box(b"minf", box(b"stbl", stsd))))


def fmp4(trun=None, video_minf=True):
    avc1 = box(b"avc1", b"\0" * 6, struct.pack(">H", 1), b"\0" * 16, struct.pack(">HH", 1280, 720), b"\0" * 50)
    mp4a = box(b"mp4a", b"\0" * 6, struct.pack(">H", 1), b"\0" * 8, struct.pack(">HHHHI", 1, 16, 0, 0, 16000 << 16))
    trex = full(b"trex", 0, 0, struct.pack(">IIIII", 1, 1, 0, 0, 0)) + full(b"trex", 0, 0, struct.pack(">IIIII", 2, 1, 0, 0, 0))
    moov = box(b"moov", full(b"mvhd", 0, 0, b"\0" * 96), trak(1, b"vide", 90000, avc1, video_minf), trak(2, b"soun", 16000, mp4a),
               box(b"mvex", trex))
    if trun is None:
        trun = full(b"trun", 0, 0x301, struct.pack(">Ii", 3, 0), *(struct.pack(">II", 3000, 100) for _ in range(3)))
    moof = box(b"moof", full(b"mfhd", 0, 0, struct.pack(">I", 1)),
               box(b"traf", full(b"tfhd", 0, 0x20000, struct.pack(">I", 1)), trun))
    return box(b"ftyp", b"isom\0\0\0\0isom") + moov + moof + box(b"mdat", b"\0" * 300)


def ts(s):
    return calendar.timegm(time.strptime(s, "%Y-%m-%d %H:%M:%S"))


def iso(t):
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(t))


@unittest.skipUnless(SERVER.exists(), f"build the server first ({SERVER} not found)")
class SearchCgiTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        rec = tmp / "raptor"
        data = fmp4()
        files = [  # path, start, seconds written
            ("2026-12-10/12-00-00.mp4", "2026-12-10 12:00:00", 300),
            ("2026-12-10/12-05-00.mp4", "2026-12-10 12:05:00", 120),
            ("2026-12-10/14-00-00.1.mp4", "2026-12-10 14:00:00", 300),
            ("2026-12-10/12-00-00_s1.mp4", "2026-12-10 12:00:00", 300),
            ("clips/2026-12-10/12-03-00.mp4", "2026-12-10 12:03:00", 60),
            ("2026-12-11/08/08-00-00.mp4", "2026-12-11 08:00:00", 300),
            ("timelapse/2026-12-10/00-00-00.mp4", "2026-12-10 00:00:00", 60),
            ("2026-12-10/notes.mp4", "2026-12-10 13:00:00", 60),
        ]
        for path, start, written in files:
            p = rec / path
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(data)
            os.utime(p, (ts(start) + written, ts(start) + written))
        conf = json.loads((ROOT / "res" / "onvif.json").read_text())
        conf.setdefault("server", {}).update({"username": USER, "password": PASS, "log_level": "FATAL"})
        conf["search"] = {"enable": True,
                          "list": f"find {rec} -name '*.mp4' -type f -exec stat -c '%Y %s %n' {{}} + 2>/dev/null"}
        cls.conf = tmp / "onvif.json"
        cls.conf.write_text(json.dumps(conf))
        conf["search"]["enable"] = False
        cls.conf_off = tmp / "onvif-off.json"
        cls.conf_off.write_text(json.dumps(dict(conf, adv_fault_if_unknown=True)))

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_cgi(self, service, body, conf=None, tz="UTC"):
        env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "REQUEST_METHOD": "POST", "TZ": tz,
               "ONVIF_SEARCH_DIR": str(Path(self.tmp.name) / "searches"),
               "CONTENT_LENGTH": str(len(body)), "CONTENT_TYPE": "application/soap+xml",
               "SCRIPT_NAME": f"/onvif/{service}", "REQUEST_URI": f"/onvif/{service}"}
        r = subprocess.run([str(SERVER), "-c", str(conf or self.conf), service], input=body.encode(), env=env,
                           cwd=ROOT / "res", capture_output=True, timeout=20)
        head, _, rest = r.stdout.decode(errors="replace").partition("\r\n\r\n")
        status = int(re.search(r"^Status: (\d+)", head, re.M).group(1)) if "Status:" in head else 200
        return status, rest

    def search(self, op, inner="", fault=False):
        st, body = self.run_cgi("search_service", envelope("search_service", op, inner))
        if fault:  # the server answers every SOAP fault with HTTP 500
            self.assertIn(st, (400, 500), body[-400:])
            self.assertIn("<SOAP-ENV:Fault>", body)
        else:
            self.assertEqual(st, 200, body[-400:])
        return body

    def find(self, op, inner):
        return re.search(r"<tse:SearchToken>([^<]+)<", self.search(op, inner)).group(1)

    def recordings(self, scope=""):
        tok = self.find("FindRecordings", f"<Scope>{scope}</Scope><KeepAliveTime>PT10S</KeepAliveTime>")
        body = self.search("GetRecordingSearchResults", f"<SearchToken>{tok}</SearchToken>")
        self.assertIn("<tt:SearchState>Completed</tt:SearchState>", body)
        return re.findall(r"<tt:RecordingInformation>\s*<tt:RecordingToken>([^<]+)<", body)

    def events(self, inner):
        tok = self.find("FindEvents", inner + "<KeepAliveTime>PT10S</KeepAliveTime>")
        body = self.search("GetEventSearchResults", f"<SearchToken>{tok}</SearchToken>")
        return [(r, t, topic.split(":")[1], v, s) for r, t, topic, v, s in re.findall(
            r"<tt:RecordingToken>([^<]+)</tt:RecordingToken>\s*<tt:TrackToken>[^<]+</tt:TrackToken>\s*<tt:Time>([^<]+)</tt:Time>"
            r".*?<wsnt:Topic[^>]*>([^<]+)</wsnt:Topic>.*?<tt:Data>\s*<tt:SimpleItem Name=\"\w+\" Value=\"(\w+)\"/>"
            r".*?<tt:StartStateEvent>(\w+)<", body, re.S)]

    # ---------------------------------------------------------------- advertisement
    def test_search_is_advertised_only_when_enabled(self):
        req = envelope("device_service", "GetServices", "<IncludeCapability>true</IncludeCapability>", auth=False)
        _, body = self.run_cgi("device_service", req)
        self.assertIn("http://www.onvif.org/ver10/search/wsdl", body)
        self.assertIn('<tse:Capabilities xmlns:tse="http://www.onvif.org/ver10/search/wsdl" MetadataSearch="false"', body)
        _, body = self.run_cgi("device_service", req, self.conf_off)
        self.assertNotIn("search_service", body)
        _, body = self.run_cgi("device_service", envelope("device_service", "GetCapabilities", "<Category>All</Category>", auth=False))
        self.assertRegex(body, r"<tt:Search><tt:XAddr>http://[^<]+/onvif/search_service</tt:XAddr>")
        status, body = self.run_cgi("search_service", envelope("search_service", "GetRecordingSummary"), self.conf_off)
        self.assertIn("ActionNotSupported", body)

    def test_service_capabilities_need_no_credentials_the_rest_do(self):
        st, body = self.run_cgi("search_service", envelope("search_service", "GetServiceCapabilities", auth=False))
        self.assertEqual(st, 200)
        self.assertIn('MetadataSearch="false"', body)
        st, _ = self.run_cgi("search_service", envelope("search_service", "GetRecordingSummary", auth=False))
        self.assertEqual(st, 401)

    # ---------------------------------------------------------------- recordings
    def test_one_recording_per_stream_tag(self):
        self.assertEqual(self.recordings(), ["Recording", "Recording_s1"])
        body = self.search("GetRecordingSummary")
        self.assertIn("<tt:NumberRecordings>2</tt:NumberRecordings>", body)
        self.assertIn(f"<tt:DataFrom>{iso(ts('2026-12-10 12:00:00'))}</tt:DataFrom>", body)
        self.assertIn(f"<tt:DataUntil>{iso(ts('2026-12-11 08:05:00'))}</tt:DataUntil>", body)

    def test_scope_and_recording_information_filter(self):
        self.assertEqual(self.recordings("<tt:IncludedRecordings>Recording_s1</tt:IncludedRecordings>"), ["Recording_s1"])
        self.assertEqual(self.recordings("<tt:IncludedSources><tt:Token>VideoSourceToken</tt:Token></tt:IncludedSources>"),
                         ["Recording", "Recording_s1"])
        f = "<tt:RecordingInformationFilter>{}</tt:RecordingInformationFilter>"
        self.assertEqual(self.recordings(f.format('boolean(//Track[TrackType = "Video"]) and boolean(//Track[TrackType = "Audio"])')),
                         ["Recording", "Recording_s1"])
        self.assertEqual(self.recordings(f.format('boolean(//Track[TrackType = "Metadata"])')), [])
        body = self.search("FindRecordings", f"<Scope>{f.format('//Source[1]')}</Scope><KeepAliveTime>PT10S</KeepAliveTime>", fault=True)
        self.assertIn("InvalidArgVal", body)

    @unittest.skipUnless(shutil.which("unshare"), "needs unshare")
    def test_the_host_name_is_escaped(self):
        # the recording's source name is the host name: escaped, it keeps the
        # answer well-formed whatever it holds
        body = envelope("search_service", "GetRecordingInformation", "<RecordingToken>Recording</RecordingToken>")
        env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "REQUEST_METHOD": "POST", "TZ": "UTC",
               "ONVIF_SEARCH_DIR": str(Path(self.tmp.name) / "searches"),
               "CONTENT_LENGTH": str(len(body)), "CONTENT_TYPE": "application/soap+xml",
               "SCRIPT_NAME": "/onvif/search_service", "REQUEST_URI": "/onvif/search_service"}
        # in a user and UTS namespace, a host name the hostname tool would refuse
        setname = ("import ctypes, os, sys; n = b'cam&<x>'; "
                   "sys.exit(77) if ctypes.CDLL(None).sethostname(n, len(n)) else os.execv(sys.argv[1], sys.argv[1:])")
        r = subprocess.run(["unshare", "-ru", sys.executable, "-c", setname, str(SERVER), "-c", str(self.conf), "search_service"],
                           input=body.encode(), env=env, cwd=ROOT / "res", capture_output=True, timeout=20)
        if r.returncode == 77:
            self.skipTest("unshare cannot set a host name here")
        out = r.stdout.decode(errors="replace").partition("\r\n\r\n")[2]
        self.assertIn("<tt:Name>cam&amp;&lt;x&gt;</tt:Name>", out)
        ET.fromstring(out)

    def test_recording_information(self):
        body = self.search("GetRecordingInformation", "<RecordingToken>Recording_s1</RecordingToken>")
        self.assertIn(f"<tt:EarliestRecording>{iso(ts('2026-12-10 12:00:00'))}</tt:EarliestRecording>", body)
        self.assertIn(f"<tt:LatestRecording>{iso(ts('2026-12-10 12:05:00'))}</tt:LatestRecording>", body)
        self.assertIn("<tt:RecordingStatus>Stopped</tt:RecordingStatus>", body)
        self.assertEqual(re.findall(r"<tt:TrackType>(\w+)<", body), ["Video", "Audio"])
        body = self.search("GetRecordingInformation", "<RecordingToken>nope</RecordingToken>", fault=True)
        self.assertIn("ter:NoRecording", body)

    def test_media_attributes_come_from_the_file(self):
        body = self.search("GetMediaAttributes", f"<Time>{iso(ts('2026-12-10 12:01:00'))}</Time>")
        self.assertEqual(re.findall(r"<tse:MediaAttributes>\s*<tt:RecordingToken>([^<]+)<", body), ["Recording", "Recording_s1"])
        self.assertIn("<tt:Width>1280</tt:Width><tt:Height>720</tt:Height><tt:Encoding>H264</tt:Encoding>"
                      "<tt:Framerate>30</tt:Framerate>", body)
        self.assertIn("<tt:Encoding>AAC</tt:Encoding><tt:Samplerate>16</tt:Samplerate>", body)
        body = self.search("GetMediaAttributes", f"<Time>{iso(ts('2026-12-10 13:00:00'))}</Time>")
        self.assertNotIn("MediaAttributes>", body.replace("GetMediaAttributesResponse>", ""))
        body = self.search("GetMediaAttributes", "<RecordingTokens>nope</RecordingTokens><Time>2026-12-10T12:00:00Z</Time>", fault=True)
        self.assertIn("ter:NoRecording", body)

    # ---------------------------------------------------------------- events
    def test_recording_history_and_motion_events(self):
        got = self.events(f"<StartPoint>{iso(ts('2026-12-10 00:00:00'))}</StartPoint>"
                          f"<EndPoint>{iso(ts('2026-12-10 23:59:59'))}</EndPoint><Scope>"
                          "<tt:IncludedRecordings>Recording</tt:IncludedRecordings></Scope><SearchFilter/>"
                          "<IncludeStartState>true</IncludeStartState>")
        rec = [(t, v, s) for r, t, topic, v, s in got if topic == "RecordingHistory/Recording/State"]
        self.assertEqual(rec, [(iso(ts("2026-12-10 00:00:00")), "false", "true"),
                               (iso(ts("2026-12-10 12:00:00")), "true", "false"),
                               (iso(ts("2026-12-10 12:07:00")), "false", "false"),
                               (iso(ts("2026-12-10 14:00:00")), "true", "false"),
                               (iso(ts("2026-12-10 14:05:00")), "false", "false")])
        motion = [(t, v) for r, t, topic, v, s in got if topic == "VideoSource/MotionAlarm"]
        self.assertEqual(motion, [(iso(ts("2026-12-10 12:03:00")), "true"), (iso(ts("2026-12-10 12:04:00")), "false")])
        self.assertEqual(len([g for g in got if g[2] == "RecordingHistory/Track/State"]), 10)

    def test_backward_search_and_topic_filter(self):
        te = ('<wsnt:TopicExpression xmlns:wsnt="http://docs.oasis-open.org/wsn/b-2" xmlns:tns1="http://www.onvif.org/ver10/topics" '
              'Dialect="http://www.onvif.org/ver10/tev/topicExpression/ConcreteSet">tns1:RecordingHistory/Recording/State'
              '</wsnt:TopicExpression>')
        got = self.events(f"<StartPoint>{iso(ts('2026-12-10 23:59:59'))}</StartPoint>"
                          f"<EndPoint>{iso(ts('2026-12-10 00:00:00'))}</EndPoint><Scope/><SearchFilter>{te}</SearchFilter>"
                          "<IncludeStartState>false</IncludeStartState>")
        self.assertEqual({g[2] for g in got}, {"RecordingHistory/Recording/State"})
        times = [g[1] for g in got]
        self.assertEqual(times, sorted(times, reverse=True))

    def test_names_in_the_repeated_dst_hour_are_read_by_their_mtime(self):
        # EST5EDT repeats 01:00-02:00 on 2026-11-01; the recorder names the
        # second pass .1: 01:30 EDT is 05:30Z, 01:30 EST 06:30Z
        root = Path(self.tmp.name) / "dst" / "raptor"
        (root / "2026-11-01").mkdir(parents=True)
        for name, start in (("01-30-00.mp4", "2026-11-01 05:30:00"), ("01-30-00.1.mp4", "2026-11-01 06:30:00")):
            p = root / "2026-11-01" / name
            p.write_bytes(fmp4())
            os.utime(p, (ts(start) + 240, ts(start) + 240))
        conf = json.loads(self.conf.read_text())
        conf["search"]["list"] = f"find {root} -name '*.mp4' -type f -exec stat -c '%Y %s %n' {{}} + 2>/dev/null"
        path = root.parent / "onvif.json"
        path.write_text(json.dumps(conf))
        tz = "EST5EDT,M3.2.0,M11.1.0"
        for at, start in (("2026-11-01 05:31:00", "2026-11-01 05:30:00"), ("2026-11-01 06:31:00", "2026-11-01 06:30:00")):
            _, body = self.run_cgi("search_service", envelope("search_service", "GetMediaAttributes", f"<Time>{iso(ts(at))}</Time>"),
                                   path, tz)
            self.assertIn(f"<tt:From>{iso(ts(start))}</tt:From>", body)
        _, body = self.run_cgi("search_service", envelope("search_service", "GetRecordingInformation",
                                                          "<RecordingToken>Recording</RecordingToken>"), path, tz)
        self.assertIn(f"<tt:EarliestRecording>{iso(ts('2026-11-01 05:30:00'))}</tt:EarliestRecording>", body)
        self.assertIn(f"<tt:LatestRecording>{iso(ts('2026-11-01 06:34:00'))}</tt:LatestRecording>", body)

    def test_paging_and_end_search(self):
        tok = self.find("FindEvents", f"<StartPoint>{iso(ts('2026-12-10 00:00:00'))}</StartPoint><Scope/><SearchFilter/>"
                        "<IncludeStartState>false</IncludeStartState><KeepAliveTime>PT10S</KeepAliveTime>")
        body = self.search("GetEventSearchResults", f"<SearchToken>{tok}</SearchToken><MaxResults>2</MaxResults>")
        self.assertEqual(body.count("<tt:Result>"), 2)
        self.assertIn("<tt:SearchState>Searching</tt:SearchState>", body)
        body = self.search("EndSearch", f"<SearchToken>{tok}</SearchToken>")
        self.assertIn("<tse:Endpoint>", body)
        body = self.search("GetEventSearchResults", f"<SearchToken>{tok}</SearchToken>", fault=True)
        self.assertIn("ter:InvalidToken", body)
        body = self.search("EndSearch", "<SearchToken>no-such-search</SearchToken>", fault=True)
        self.assertIn("ter:InvalidToken", body)


    def test_backward_search_has_the_states_at_both_ends(self):
        # SEARCH-3-1-11: endpoints inside the recording; the same changes both
        # ways, the states at StartPoint, and at EndPoint when backward
        a, b = iso(ts("2026-12-10 12:02:00")), iso(ts("2026-12-10 14:03:00"))
        scope = "<Scope><tt:IncludedRecordings>Recording</tt:IncludedRecordings></Scope><SearchFilter/>"
        fwd = self.events(f"<StartPoint>{a}</StartPoint><EndPoint>{b}</EndPoint>{scope}<IncludeStartState>true</IncludeStartState>")
        bwd = self.events(f"<StartPoint>{b}</StartPoint><EndPoint>{a}</EndPoint>{scope}<IncludeStartState>true</IncludeStartState>")
        real = lambda ev: sorted(g for g in ev if g[4] == "false")  # noqa: E731
        self.assertEqual(real(fwd), real(bwd))
        self.assertEqual({(g[1], g[2], g[3]) for g in fwd if g[4] == "true"},
                         {(a, "RecordingHistory/Recording/State", "true"), (a, "RecordingHistory/Track/State", "true")})
        self.assertEqual({(g[1], g[2], g[3]) for g in bwd if g[4] == "true"},
                         {(b, "RecordingHistory/Recording/State", "true"), (b, "RecordingHistory/Track/State", "true"),
                          (a, "RecordingHistory/Recording/State", "true"), (a, "RecordingHistory/Track/State", "true")})
        self.assertEqual([g[1] for g in bwd if g[4] == "true"][-3:], [a, a, a])  # the EndPoint states come last
        rec = [g[3] for g in real(fwd) if g[2] == "RecordingHistory/Recording/State"]
        self.assertEqual(rec, ["false", "true"])  # 12:07 off, 14:00 on: changes alternate after the start state

    def test_paging_holds_its_place_when_the_listing_changes(self):
        # a page, the recorder deleting the oldest file, then the rest and
        # once more past the end: nothing repeated or skipped, no wrap
        root = Path(self.tmp.name) / "paging" / "raptor"
        (root / "2026-12-09").mkdir(parents=True)
        for h in range(4):
            p = root / "2026-12-09" / f"{10 + 2 * h:02d}-00-00.mp4"
            p.write_bytes(fmp4())
            os.utime(p, (ts(f"2026-12-09 {10 + 2 * h:02d}:00:00") + 300,) * 2)
        conf = json.loads(self.conf.read_text())
        conf["search"]["list"] = f"find {root} -name '*.mp4' -type f -exec stat -c '%Y %s %n' {{}} + 2>/dev/null"
        path = root.parent / "onvif.json"
        path.write_text(json.dumps(conf))
        te = ('<wsnt:TopicExpression xmlns:wsnt="http://docs.oasis-open.org/wsn/b-2" xmlns:tns1="http://www.onvif.org/ver10/topics" '
              'Dialect="http://www.onvif.org/ver10/tev/topicExpression/ConcreteSet">tns1:RecordingHistory/Recording/State</wsnt:TopicExpression>')

        def call(op, inner):
            _, body = self.run_cgi("search_service", envelope("search_service", op, inner), path)
            return body

        tok = re.search(r"<tse:SearchToken>([^<]+)<", call("FindEvents", f"<StartPoint>{iso(ts('2026-12-09 00:00:00'))}</StartPoint>"
                        f"<Scope/><SearchFilter>{te}</SearchFilter><IncludeStartState>false</IncludeStartState>"
                        "<KeepAliveTime>PT10S</KeepAliveTime>")).group(1)
        times = lambda b: re.findall(r"<tt:Time>([^<]+)</tt:Time>", b)  # noqa: E731
        first = call("GetEventSearchResults", f"<SearchToken>{tok}</SearchToken><MaxResults>3</MaxResults>")
        (root / "2026-12-09" / "10-00-00.mp4").unlink()
        rest = call("GetEventSearchResults", f"<SearchToken>{tok}</SearchToken>")
        after = call("GetEventSearchResults", f"<SearchToken>{tok}</SearchToken>")
        state = call("GetSearchState", f"<SearchToken>{tok}</SearchToken>")
        self.assertEqual(times(first), [iso(ts(f"2026-12-09 {t}")) for t in ("10:00:00", "10:05:00", "12:00:00")])
        self.assertEqual(times(rest), [iso(ts(f"2026-12-09 {t}")) for t in ("12:05:00", "14:00:00", "14:05:00", "16:00:00", "16:05:00")])
        self.assertIn("<tt:SearchState>Completed</tt:SearchState>", rest)
        self.assertEqual(times(after), [])
        self.assertIn("<tt:SearchState>Completed</tt:SearchState>", after)
        self.assertIn("<tse:State>Completed</tse:State>", state)

    def test_a_fragment_without_sample_durations_is_not_walked(self):
        # a trun with no per-sample fields and a huge count, as a damaged
        # card can hold: answered at once
        root = Path(self.tmp.name) / "trun" / "raptor"
        (root / "2026-12-08").mkdir(parents=True)
        p = root / "2026-12-08" / "10-00-00.mp4"
        p.write_bytes(fmp4(trun=full(b"trun", 0, 0x001, struct.pack(">Ii", 0xFFFFFFFF, 0))))
        os.utime(p, (ts("2026-12-08 10:05:00"),) * 2)
        conf = json.loads(self.conf.read_text())
        conf["search"]["list"] = f"find {root} -name '*.mp4' -type f -exec stat -c '%Y %s %n' {{}} + 2>/dev/null"
        path = root.parent / "onvif.json"
        path.write_text(json.dumps(conf))
        t0 = time.monotonic()
        _, body = self.run_cgi("search_service", envelope("search_service", "GetMediaAttributes",
                                                          f"<Time>{iso(ts('2026-12-08 10:01:00'))}</Time>"), path)
        self.assertLess(time.monotonic() - t0, 2.0)
        self.assertIn("<tt:Width>1280</tt:Width>", body)

    def test_a_track_without_minf_is_skipped(self):
        # a corrupt moov: the video track has no minf; the audio track is
        # still read, and no size is used before it is set (run the
        # sanitizer build to see the difference)
        root = Path(self.tmp.name) / "nominf" / "raptor"
        (root / "2026-12-08").mkdir(parents=True)
        p = root / "2026-12-08" / "10-00-00.mp4"
        p.write_bytes(fmp4(video_minf=False))
        os.utime(p, (ts("2026-12-08 10:05:00"),) * 2)
        conf = json.loads(self.conf.read_text())
        conf["search"]["list"] = f"find {root} -name '*.mp4' -type f -exec stat -c '%Y %s %n' {{}} + 2>/dev/null"
        path = root.parent / "onvif.json"
        path.write_text(json.dumps(conf))
        st, body = self.run_cgi("search_service", envelope("search_service", "GetMediaAttributes",
                                                           f"<Time>{iso(ts('2026-12-08 10:01:00'))}</Time>"), path)
        self.assertEqual(st, 200, body[-400:])
        self.assertNotIn("<tt:Width>", body)
        self.assertIn("<tt:Samplerate>16</tt:Samplerate>", body)

    def test_a_moment_opens_before_it_closes(self):
        # a file whose mtime is far from its name (a clock step) is a moment:
        # true then false at the same instant, false then true backward
        root = Path(self.tmp.name) / "moment" / "raptor"
        (root / "2026-12-07").mkdir(parents=True)
        p = root / "2026-12-07" / "09-00-00.mp4"
        p.write_bytes(fmp4())
        os.utime(p, (ts("2026-12-07 09:00:00") + 5 * 86400,) * 2)
        conf = json.loads(self.conf.read_text())
        conf["search"]["list"] = f"find {root} -name '*.mp4' -type f -exec stat -c '%Y %s %n' {{}} + 2>/dev/null"
        path = root.parent / "onvif.json"
        path.write_text(json.dumps(conf))
        te = ('<wsnt:TopicExpression xmlns:wsnt="http://docs.oasis-open.org/wsn/b-2" xmlns:tns1="http://www.onvif.org/ver10/topics" '
              'Dialect="http://www.onvif.org/ver10/tev/topicExpression/ConcreteSet">tns1:RecordingHistory/Recording/State</wsnt:TopicExpression>')
        a, b = iso(ts("2026-12-07 00:00:00")), iso(ts("2026-12-07 23:00:00"))
        for start, end, want in ((a, b, ["true", "false"]), (b, a, ["false", "true"])):
            _, body = self.run_cgi("search_service", envelope("search_service", "FindEvents", f"<StartPoint>{start}</StartPoint>"
                                   f"<EndPoint>{end}</EndPoint><Scope/><SearchFilter>{te}</SearchFilter>"
                                   "<IncludeStartState>false</IncludeStartState><KeepAliveTime>PT10S</KeepAliveTime>"), path)
            tok = re.search(r"<tse:SearchToken>([^<]+)<", body).group(1)
            _, body = self.run_cgi("search_service", envelope("search_service", "GetEventSearchResults",
                                                              f"<SearchToken>{tok}</SearchToken>"), path)
            self.assertEqual(re.findall(r'Name="IsRecording" Value="(\w+)"', body), want)

    def test_an_unsupported_search_operation_faults(self):
        # FindMetadata is not offered: ter:ActionNotSupported even with
        # adv_fault_if_unknown off (an empty answer would not declare tse:)
        body = self.search("FindMetadata", f"<StartPoint>{iso(ts('2026-12-10 00:00:00'))}</StartPoint>", fault=True)
        self.assertIn("ActionNotSupported", body)


if __name__ == "__main__":
    unittest.main()
