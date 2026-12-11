#!/usr/bin/env python3
"""compare.py: onvifcheck against two independent clients, operation by operation.

    compare.py ONVIFCHECK_DIR AGSH.jsonl ONVIFGO_DIR [--md OUT.md]

ONVIFCHECK_DIR is an onvifcheck -o folder (its trace/ holds every call, NNNN-service-Op.xml,
headed by the HTTP status). AGSH.jsonl is agsh-check.js's output (agsh/onvif, WS-Security and
HTTP Digest). ONVIFGO_DIR holds onvif-diagnostics' JSON report and XML capture archive.

For each operation a second client called, it prints whether that client got an answer and
whether onvifcheck's own calls of the operation got HTTP 200; a row where they differ is a
disagreement to explain. It then runs onvifcheck's 26.06 schema check over onvif-go's captured
responses: XML that another client asked for, in its own request form.
"""
from __future__ import annotations

import argparse
import json
import pathlib
import re
import sys
import tarfile
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))

# onvif-go report sections -> service:Operation
OG_SECTIONS = {
    "system_datetime": "device:GetSystemDateAndTime",
    "device_info": "device:GetDeviceInformation",
    "capabilities": "device:GetCapabilities",
    "profiles": "media:GetProfiles",
    "stream_uris": "media:GetStreamUri",
    "snapshot_uris": "media:GetSnapshotUri",
    "video_encoders": "media:GetVideoEncoderConfiguration",
    "imaging_settings": "imaging:GetImagingSettings",
    "ptz_status": "ptz:GetStatus",
    "ptz_presets": "ptz:GetPresets",
}


def onvifcheck_calls(d: pathlib.Path) -> dict[str, set[int]]:
    """service:Operation -> the HTTP statuses onvifcheck saw for it."""
    out: dict[str, set[int]] = {}
    for f in sorted((d / "trace").glob("*.xml")):
        m = re.match(r"\d+-([a-z0-9]+)-([A-Za-z0-9]+)\.xml$", f.name)
        if not m:
            continue
        head = f.open(encoding="utf-8", errors="replace").readline()
        st = re.search(r"-> HTTP (\d+)", head)
        out.setdefault(f"{m.group(1)}:{m.group(2)}", set()).add(int(st.group(1)) if st else 0)
    return out


def agsh_results(p: pathlib.Path) -> dict[str, dict[str, tuple[bool, str]]]:
    out: dict[str, dict[str, tuple[bool, str]]] = {}
    for line in p.read_text(encoding="utf-8").splitlines():
        r = json.loads(line)
        if "." not in r["op"]:
            continue
        svc, op = r["op"].split(".", 1)
        key = f"{svc.lower()}:{op[0].upper()}{op[1:]}"
        out.setdefault(key, {})[r["auth"]] = (r["ok"], "" if r["ok"] else r.get("error", ""))
    return out


def onvifgo_results(d: pathlib.Path) -> tuple[dict[str, tuple[bool, str]], pathlib.Path | None]:
    rep = next(iter(sorted(d.glob("*.json"))), None)
    out: dict[str, tuple[bool, str]] = {}
    if rep:
        data = json.loads(rep.read_text(encoding="utf-8"))
        for sec, key in OG_SECTIONS.items():
            v = data.get(sec)
            if v is None:
                continue
            items = v if isinstance(v, list) else [v]
            ok = all(i.get("success") for i in items) if items else False
            err = "; ".join(str(i.get("error", "")) for i in items if not i.get("success"))
            out[key] = (ok, err)
    arc = next(iter(sorted(d.glob("*xmlcapture*.tar.gz"))), None)
    return out, arc


def validate_capture(arc: pathlib.Path) -> list[tuple[str, list[str] | None]]:
    from lxml import etree

    from onvifcheck.schema import SpecValidator
    v = SpecValidator(auto_fetch=False)
    rows = []
    with tempfile.TemporaryDirectory() as t:
        with tarfile.open(arc) as tf:
            tf.extractall(t, filter="data")
        for f in sorted(pathlib.Path(t).rglob("*_response.xml")):
            try:
                root = etree.parse(str(f), etree.XMLParser(resolve_entities=False, no_network=True)).getroot()
            except etree.XMLSyntaxError as e:
                rows.append((f.name, [f"not XML: {e}"]))
                continue
            body = root.find("{http://www.w3.org/2003/05/soap-envelope}Body")
            el = body[0] if body is not None and len(body) else None
            errs = v.validate(el) if el is not None else ["no SOAP 1.2 body"]
            # the capture is Go encoding/xml's re-serialisation (xmlns:_xmlns,
            # _xmlns:tt=...), not the device's bytes: element structure survives,
            # QName values in content lose their prefix binding. Drop only those.
            if errs:
                errs = [e for e in errs if "no corresponding namespace declaration" not in e
                        and "atomic type 'xs:QName'" not in e]
            rows.append((f.name, errs))
    return rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("onvifcheck_dir", type=pathlib.Path)
    ap.add_argument("agsh", type=pathlib.Path)
    ap.add_argument("onvifgo_dir", type=pathlib.Path)
    ap.add_argument("--md", type=pathlib.Path)
    a = ap.parse_args()

    oc = onvifcheck_calls(a.onvifcheck_dir)
    ag = agsh_results(a.agsh)
    og, arc = onvifgo_results(a.onvifgo_dir)
    lines = ["| Operation | onvifcheck HTTP | agsh WSSE | agsh Digest | onvif-go | Agree |", "|---|---|---|---|---|---|"]
    disagree = 0
    for key in sorted(set(ag) | set(og)):
        codes = oc.get(key, set())
        mine = 200 in codes if codes else None
        # onvifcheck and onvif-go sign with WS-Security: the operation verdicts are compared on
        # that login; agsh's digest-only run is compared below with onvifcheck's own digest test
        others = [x for x in (ag.get(key, {}).get("wsse"), og.get(key)) if x]
        agree = mine is None or all(ok == mine for ok, _ in others)
        disagree += not agree

        def cell(x):
            return "" if not x else ("ok" if x[0] else f"error: {x[1][:60]}")
        lines.append(f"| {key} | {','.join(map(str, sorted(codes))) or 'not called'} | "
                     f"{cell(ag.get(key, {}).get('wsse'))} | {cell(ag.get(key, {}).get('digest'))} | "
                     f"{cell(og.get(key))} | {'yes' if agree else '**no**'} |")
    lines.append("")
    lines.append(f"{disagree} disagreement(s) over {len(set(ag) | set(og))} operations (WS-Security).")
    # only where the WS-Security login got an answer: an operation that fails either way is
    # not a digest problem
    dig = [v["digest"] for v in ag.values() if "digest" in v and v.get("wsse", (False,))[0]]
    dig_ok = sum(ok for ok, _ in dig)
    status = {}
    csv_path = a.onvifcheck_dir / "results.csv"
    if csv_path.exists():
        import csv
        with csv_path.open(encoding="utf-8") as f:
            status = {r["id"]: r["status"] for r in csv.DictReader(f)}
    sec = status.get("SECURITY-1-1-2", "not run")
    agsh_says = "PASS" if dig and dig_ok == len(dig) else "FAIL"
    same = sec == agsh_says or (sec == "WARN" and 0 < dig_ok < len(dig))
    disagree += not same
    lines.append(f"HTTP Digest only: agsh {dig_ok}/{len(dig)} operations answered; onvifcheck SECURITY-1-1-2 "
                 f"{sec}: {'agree' if same else '**disagree**'}.")
    if arc:
        rows = validate_capture(arc)
        bad = [(n, e) for n, e in rows if e]
        lines += ["", f"onvif-go capture: {len(rows)} responses, {len(bad)} with schema errors (26.06; the capture is "
                      "re-serialised by Go, so QName-binding errors are not counted)."]
        lines += [f"- {n}: {'; '.join(e)[:300]}" for n, e in bad]
    text = "\n".join(lines)
    print(text)
    if a.md:
        a.md.write_text(text + "\n", encoding="utf-8")
    return 1 if disagree else 0


if __name__ == "__main__":
    sys.exit(main())
