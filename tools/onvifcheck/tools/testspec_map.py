#!/usr/bin/env python3
"""testspec_map: what the official ONVIF device test specifications ask, per
profile, and which of it onvifcheck tests.

Reads a clone of github.com/onvif/testspecs (device/*.xml, DocBook) and
onvifcheck's own test registry, plus any onvifcheck results.json files (the
operations each test exercised on a camera). Contacts no camera.

    python testspec_map.py [--testspecs DIR] [--runs results.json ...]
                           [--features OUT.csv] [--cases OUT.csv] [--profiles S,T,G]

Writes two CSVs (LF line ends):
  features: one row per profile feature (Profiles Conformance DTS): profile,
            M/C, category, feature, the official test cases that exercise it,
            and the onvifcheck tests that do (by ID, or by an operation they
            send);
  cases:    one row per official test case of the specs those profiles use:
            spec, ID, title, feature under test, the profiles that need it,
            and whether onvifcheck has a test of that ID.

Matching a feature to its test cases is by the operation name in each test
case's "Feature Under Test" within the specs of that service, plus a short
keyword table for features that are not operations (HTTP Digest, RTP/UDP,
topics). It is an index for a reader, not the Device Test Tool's own
feature-discovery logic.
"""
from __future__ import annotations

import argparse
import csv
import json
import os
import re
import sys

from lxml import etree

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))  # the repo root, for the onvifcheck package

DEFAULT_SPECS = os.environ.get("ONVIF_TESTSPECS", "testspecs")  # a clone of github.com/onvif/testspecs

SPEC = {  # short key -> file stem
    "base": "Base", "media": "Media_Configuration", "media2": "Media2_Configuration",
    "rtss": "Real_Time_Streaming", "rtss2": "Real_Time_Streaming_using_Media2",
    "ptz": "PTZ", "imaging": "Imaging", "events": "Event_Handling", "deviceio": "DeviceIO",
    "recording": "Recording_Control", "search": "Recording_Search", "replay": "Replay_Control",
    "receiver": "Receiver", "security": "Security_Configuration", "auth": "Authentication_Behavior",
    "analytics": "Analytics_Engine",
}
SVC_SPECS = {  # the "(Service)" of a feature -> specs to search
    "device management": ["base"], "media": ["media", "rtss"], "media 2": ["media2", "rtss2"],
    "media2": ["media2", "rtss2"], "ptz": ["ptz"], "imaging": ["imaging"], "event": ["events"],
    "events": ["events"], "deviceio": ["deviceio"], "recording control": ["recording"],
    "recording search": ["search"], "replay": ["replay"], "receiver": ["receiver"],
    "streaming": ["rtss", "rtss2"], "analytics": ["analytics"],
}
# Profile S has no M/C split in its table; Profile S 1.3 section 7 lists these
# categories as conditional, the rest as mandatory.
S_CONDITIONAL = ("PTZ", "Audio", "Relay", "NTP", "Dynamic DNS", "Zero Configuration",
                 "IP Address Filtering", "Multicast", "Metadata")
# features that are not one operation: (regex on the feature) -> [(spec, regex on title or feature)]
KEYWORDS = [
    (r"HTTP Digest", [("base", r"DIGEST"), ("security", r"DIGEST"), ("auth", r"DIGEST")]),
    (r"WS-UsernameToken", [("base", r"USERNAME ?TOKEN|WS-?USERNAME")]),
    (r"RTSP Digest", [("rtss", r"DIGEST"), ("rtss2", r"DIGEST")]),
    (r"WS-Discovery", [("base", r"^DISCOVERY|HELLO|BYE|PROBE|RESOLVE|SCOPE")]),
    (r"Media Streaming RTSP \(JPEG", [("rtss", r"JPEG.*(EXTENSION|HEADER)")]),
    (r"Media Streaming RTSP$|Video Streaming using RTSP", [("rtss", r"VIDEO|RTSP"), ("rtss2", r"VIDEO|RTSP")]),
    (r"RTP/UDP Multicast|Multicast", [("rtss", r"MULTICAST"), ("rtss2", r"MULTICAST")]),
    (r"RTP/UDP \(", [("rtss2", r"RTP/UDP|UDP UNICAST")]),
    (r"RTP/RTSP/TCP/WebSocket", [("rtss2", r"WEBSOCKET")]),
    (r"RTP/RTSP/HTTPS/TCP", [("rtss2", r"HTTPS")]),
    (r"RTP/RTSP/HTTP/TCP", [("rtss2", r"HTTP/TCP|HTTP TRANSPORT|RTSP/HTTP")]),
    (r"Back Channel", [("rtss", r"BACKCHANNEL|BACK CHANNEL"), ("rtss2", r"BACKCHANNEL|BACK CHANNEL")]),
    (r"Audio Streaming using RTSP", [("rtss2", r"AUDIO")]),
    (r"Metadata Streaming", [("rtss2", r"METADATA"), ("rtss", r"METADATA")]),
    (r"H\.264 Encoding", [("media2", r"H\.?264"), ("rtss2", r"H\.?264")]),
    (r"H\.265 Encoding", [("media2", r"H\.?265"), ("rtss2", r"H\.?265")]),
    (r"AAC|G\.711", [("media2", r"AUDIO"), ("rtss2", r"AUDIO")]),
    (r"MaxPullPoint|At least two PullPoint", [("events", r"PULLPOINT|PULL POINT")]),
    (r"Message ?Content ?Filter", [("events", r"MESSAGE ?CONTENT|CONTENT FILTER")]),
    (r"TopicFilter", [("events", r"TOPIC")]),
    (r"Notify|Subscribe", [("events", r"NOTIFY|BASIC NOTIFICATION|SUBSCRI")]),
    (r"PullMessage", [("events", r"PULL ?MESSAGES|PULLPOINT")]),
    (r"^tns1:Media/", [("media2", r"PROFILECHANGED|CONFIGURATIONCHANGED|CONFIGURATION CHANGE|PROFILE CHANGE")]),
    (r"tns1:VideoSource/MotionAlarm", [("events", r"MOTION"), ("imaging", r"MOTION")]),
    (r"tns1:VideoSource/(GlobalScene|ImageToo)", [("events", r"TAMPER|SCENE|IMAGE ?TOO"), ("imaging", r"TAMPER|IMAGE ?TOO")]),
    (r"tns1:RuleEngine/MotionRegion", [("analytics", r"MOTION REGION")]),
    (r"tns1:Device/Trigger/Relay", [("deviceio", r"RELAY")]),
    (r"tns1:Device/Trigger/DigitalInput", [("deviceio", r"DIGITAL INPUT")]),
    (r"tns1:RecordingHistory", [("search", r"RECORDINGHISTORY|RECORDING HISTORY|STATE EVENT")]),
    (r"tns1:RecordingConfig/(\w+)", [("recording", None)]),   # None: the topic's own word
    (r"tns1:Receiver/", [("receiver", r"EVENT|STATE|CONNECTION")]),
    (r"XPath dialect", [("search", r"XPATH|FIND EVENTS|FINDEVENTS")]),
    (r"RTP header extension|onvif-replay|Media Replay|Reverse Replay|Encodings \(JPEG", [("replay", r"REPLAY|REVERSE|RTP")]),
    (r"Media Streaming using RTSP", [("receiver", r"RTSP|RECEIVER")]),
    (r"PositionGenericSpace|SphericalPositionSpace|StatusPosition", [("ptz", r"ABSOLUTE")]),
    (r"VelocityGenericSpace", [("ptz", r"CONTINUOUS")]),
    (r"MoveStatus", [("ptz", r"STATUS|CONTINUOUS|ABSOLUTE")]),
    (r"HomeSupported", [("ptz", r"HOME")]),
    (r"MaximumNumberOfPresets", [("ptz", r"PRESET")]),
    (r"GetStreamUri \(Media 2\)", [("rtss2", r"STREAMING|VIDEO|AUDIO|METADATA")]),
    (r"tt:(IRLamp|Wiper|Washer|WashingProcedure)", [("ptz", r"AUXILIARY"), ("base", r"AUXILIARY")]),
    (r"Ready-to-use Media Profile for PTZ", [("ptz", r"PROFILE|CONFIGURATION")]),
    (r"Ready-to-use Media Profile for streaming", [("media2", r"READY|PROFILE"), ("rtss2", r"VIDEO")]),
    (r"System Reboot", [("base", r"REBOOT")]),
    (r"CreateOSD", [("media2", r"OSD")]),
    (r"MaximumNumberOfProfiles", [("media2", r"CAPABILIT")]),
]
# onvifcheck X- tests that stand for an official feature but send no operation
# of that name (RTSP is not SOAP)
X_COVERS = {
    "X-RTSP-PLAY-TCP": ["Media Streaming RTSP", "Video Streaming using RTSP", "RTSP Digest"],
    "X-RTSP-PLAY-UDP": ["RTP/UDP (Streaming)"],
    "X-RTSP-AUTH-FORMS": ["RTSP Digest"],
    "X-MEDIA-URI": ["Media Streaming RTSP", "Video Streaming using RTSP"],
    "DISCOVERY-1-1-6": ["WS-Discovery"], "DISCOVERY-1-1-3": ["WS-Discovery"],
    "SECURITY-1-1-1": ["WS-UsernameToken"], "SECURITY-1-1-2": ["HTTP Digest"],
    "EVENT-3-1-15": ["PullMessage", "Renew", "Unsubscribe", "SetSynchronizationPoint"],
    "EVENT-2-1-9": ["Notify", "Subscribe"],
}


def ln(e):
    return etree.QName(e).localname if isinstance(e.tag, str) else ""


def txt(e):
    return re.sub(r"\s+", " ", "".join(e.itertext())).strip()


def parse(path):
    return etree.parse(path, etree.XMLParser(recover=True, remove_comments=True, huge_tree=True))


def spec_path(root, key):
    return os.path.join(root, "device", f"ONVIF_{SPEC[key]}_Device_Test_Specification.xml")


def cases(root, key):
    """Every test case of one spec: id, title, feature under test, wsdl."""
    t = parse(spec_path(root, key))
    out = []
    for em in t.iter("{*}emphasis", "emphasis"):
        if (em.text or "").strip() != "Test Case ID:":
            continue
        para = em.getparent()
        tid = (em.tail or "").strip()
        sec = para.getparent()
        title = next((txt(c) for c in sec if ln(c) == "title"), "")
        fields = {}
        for p in sec:
            if ln(p) != "para":
                continue
            b = p.find("{*}emphasis") if p.find("{*}emphasis") is not None else p.find("emphasis")
            if b is not None and (b.text or "").strip().endswith(":"):
                fields[b.text.strip()[:-1]] = (b.tail or "").strip() + "".join(
                    (txt(x) if isinstance(x.tag, str) else "") + (x.tail or "") for x in b.itersiblings())
        out.append({"spec": key, "id": tid, "title": title,
                    "feature": re.sub(r"\s+", " ", fields.get("Feature Under Test", "")).strip(),
                    "wsdl": fields.get("WSDL Reference", "").strip()})
    return out


def profile_features(root, profiles):
    t = parse(os.path.join(root, "device", "ONVIF_Profiles_Conformance_Device_Test_Specification.xml"))
    rows = []
    for title in t.iter("{*}title", "title"):
        m = re.match(r"Profile (\w) Features Categories", txt(title))
        if not m or m.group(1) not in profiles:
            continue
        prof, level, cat = m.group(1), "", ""
        for row in title.getparent().iter("{*}row", "row"):
            ents = [e for e in row if ln(e) == "entry"]
            if len(ents) == 1 and ents[0].get("namest"):
                h = txt(ents[0])
                level = "M" if "Mandatory" in h else "C" if "Conditional" in h else h
                continue
            if len(ents) == 2:
                cat, feat = txt(ents[0]), txt(ents[1])
            else:
                feat = txt(ents[0])
            lv = level
            if prof == "S":
                lv = "C" if any(k.lower() in cat.lower() for k in S_CONDITIONAL) else "M"
            rows.append({"profile": prof, "level": lv, "category": cat,
                         "feature": feat.replace("“", '"').replace("”", '"')})
    return rows


def feature_specs(prof, cat, feat):
    m = re.search(r"\(([^()]*)\)\s*$", feat)
    svc = (m.group(1).strip().lower() if m else "")
    if svc in SVC_SPECS:
        return SVC_SPECS[svc]
    c = cat.lower()
    if "ptz" in c:
        return ["ptz"]
    if "event" in c:
        return ["events"]
    if "relay" in c:
        return ["deviceio", "base"]
    if any(k in c for k in ("media", "video", "audio", "metadata", "multicast")):
        return ["media2", "rtss2"] if prof == "T" else ["media", "rtss"]
    if "imaging" in c:
        return ["imaging"]
    return ["base"]


def match(feat, specs, by_spec, prof, cat):
    """The official test cases for one feature."""
    found = []
    for rx, targets in KEYWORDS:
        mm = re.search(rx, feat)
        if not mm:
            continue
        for key, trx in targets:
            for c in by_spec.get(key, []):
                hay = (c["title"] + " " + c["feature"]).upper()
                if trx is None:
                    word = (mm.group(1) if mm.groups() else re.sub(r"\W+", "", feat.split("/")[-1].split(" ")[0]))
                    if word and re.sub(r"[^A-Z]", "", word.upper()) in re.sub(r"[^A-Z]", "", hay):
                        found.append(c["id"])
                elif re.search(trx, hay):
                    found.append(c["id"])
        if found:
            return sorted(set(found))
    m = re.match(r"(?:Command )?([A-Z][A-Za-z0-9]+)", feat.replace("Create Recording", "CreateRecording")
                 .replace("Delete Recording", "DeleteRecording"))
    if m:
        op = m.group(1)
        for key in specs:
            for c in by_spec.get(key, []):
                stem = re.sub(r"[^A-Z]", "", op.upper()).rstrip("S")
                if stem in re.sub(r"[^A-Z]", "", (c["feature"] + " " + c["title"]).upper()):
                    found.append(c["id"])
    return sorted(set(found))


def op_of(feat):
    m = re.match(r"(?:Command )?([A-Z][A-Za-z0-9]+)\b", feat)
    return m.group(1) if m else None


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--testspecs", default=DEFAULT_SPECS)
    ap.add_argument("--runs", nargs="*", default=[], help="onvifcheck results.json files (the ops each test sent)")
    ap.add_argument("--profiles", default="S,T,G")
    ap.add_argument("--features", help="write the per-feature CSV here")
    ap.add_argument("--cases", help="write the per-test-case CSV here")
    a = ap.parse_args(argv)
    if not os.path.isdir(os.path.join(a.testspecs, "device")):
        ap.error(f"no onvif/testspecs clone at {a.testspecs!r}: clone https://github.com/onvif/testspecs "
                 "and give it with --testspecs or ONVIF_TESTSPECS")
    profiles = a.profiles.split(",")

    from onvifcheck import cli  # noqa: F401  (imports every t_*.py, filling the registry)
    from onvifcheck.core import TESTS
    ours = {t.id: t for t in TESTS}
    ops_by_test = {}
    for p in a.runs:
        for r in json.load(open(p))["results"]:
            ops_by_test.setdefault(r["id"], set()).update(r.get("ops") or [])
    tests_by_op = {}
    for tid, ops in ops_by_test.items():
        for o in ops:
            tests_by_op.setdefault(o.split(":", 1)[1], set()).add(tid)

    by_spec = {k: cases(a.testspecs, k) for k in SPEC if os.path.exists(spec_path(a.testspecs, k))}
    feats = profile_features(a.testspecs, profiles)
    need = {}  # case id -> set of profiles
    for f in feats:
        specs = feature_specs(f["profile"], f["category"], f["feature"])
        f["official_cases"] = match(f["feature"], specs, by_spec, f["profile"], f["category"])
        for cid in f["official_cases"]:
            need.setdefault(cid, set()).add(f["profile"] + f["level"])
        by_id = [c for c in f["official_cases"] if c in ours]
        op = op_of(f["feature"])
        by_op = sorted(tests_by_op.get(op, ())) if op else []
        by_x = sorted(t for t, names in X_COVERS.items() if t in ours and any(n in f["feature"] for n in names))
        f["onvifcheck_by_id"] = by_id
        f["onvifcheck_by_op"] = sorted(set(by_op + by_x) - set(by_id))
        f["covered"] = "id" if by_id else ("op" if f["onvifcheck_by_op"] else "")

    if a.features:
        with open(a.features, "w", newline="") as fh:
            w = csv.writer(fh, lineterminator="\n")
            w.writerow(["profile", "level", "category", "feature", "official_cases", "onvifcheck_by_id",
                        "onvifcheck_by_op", "covered"])
            for f in feats:
                w.writerow([f["profile"], f["level"], f["category"], f["feature"], " ".join(f["official_cases"]),
                            " ".join(f["onvifcheck_by_id"]), " ".join(f["onvifcheck_by_op"]), f["covered"]])
    if a.cases:
        with open(a.cases, "w", newline="") as fh:
            w = csv.writer(fh, lineterminator="\n")
            w.writerow(["spec", "id", "title", "feature_under_test", "profiles", "onvifcheck"])
            for key, cs in by_spec.items():
                for c in cs:
                    w.writerow([SPEC[key], c["id"], c["title"], c["feature"],
                                " ".join(sorted(need.get(c["id"], ()))), "yes" if c["id"] in ours else ""])

    # summary on stdout
    for p in profiles:
        for lv in ("M", "C"):
            fs = [f for f in feats if f["profile"] == p and f["level"] == lv]
            if not fs:
                continue
            cov = sum(1 for f in fs if f["covered"])
            mapped = sum(1 for f in fs if f["official_cases"])
            print(f"Profile {p} {lv}: {len(fs)} features, {mapped} mapped to official cases, "
                  f"{cov} tested by onvifcheck ({sum(1 for f in fs if f['covered'] == 'id')} by ID)")
    ncase = sum(len(v) for v in by_spec.values())
    print(f"{ncase} official test cases in {len(by_spec)} specs; onvifcheck has "
          f"{sum(1 for k in ours if not k.startswith('X-'))} official IDs, "
          f"{sum(1 for k in ours if k.startswith('X-'))} X- tests")
    return 0


if __name__ == "__main__":
    sys.exit(main())
