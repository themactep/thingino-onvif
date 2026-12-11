#!/usr/bin/env python3
"""Relay events past MAX_EVENTS are skipped, and the config still loads.

The loader adds one event for every relay output after the configured
events. When the two together came to more than MAX_EVENTS (read from
src/utils.h), it returned an error for the whole file: the CGI then answered
no request and onvif_notify_server did not start. The cases use
res/onvif.json and its two relays with events added up to MAX_EVENTS - 1:
the CGI answers GetSystemDateAndTime, lists both relays in GetRelayOutputs,
and lists one relay topic in GetEventProperties, for the one relay event that
fits; with MAX_EVENTS configured events it still answers, with no relay
event. A third case starts the built notify server in a user, mount and
network namespace (tmpfs over /run, /var and /dev/shm) with the first config
and checks that it is running a second after its pid file appears; it is skipped where unshare
cannot make the namespace. Build the servers first (make, or make debug for
AddressSanitizer); set ONVIF_SERVER and ONVIF_NOTIFY_SERVER to their paths
when they are not at the top of the tree. The host must have no streamer
config (/run/prudynt.json, /etc/prudynt.json, /etc/streamer.d/rtsp.json,
/etc/timps.conf, /etc/raptor.conf), whose login would take the place of the
one set here; the CGI cases are skipped when it does.
"""

from __future__ import annotations

import base64
import datetime
import hashlib
import json
import os
import re
import secrets
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SERVER = Path(os.environ.get("ONVIF_SERVER", ROOT / "onvif_simple_server"))
NOTIFY = Path(os.environ.get("ONVIF_NOTIFY_SERVER", ROOT / "onvif_notify_server"))
USER, PASS = "tester", secrets.token_hex(8)
STREAMER_CONFIGS = ["/run/prudynt.json", "/etc/prudynt.json", "/etc/streamer.d/rtsp.json", "/etc/timps.conf", "/etc/raptor.conf"]
EXTRA_TOPIC = "tns1:Device/Trigger/DigitalInput"
MAX_EVENTS = int(re.search(r"^#define MAX_EVENTS (\d+)", (ROOT / "src" / "utils.h").read_text(), re.M).group(1))
NS = {"device_service": "http://www.onvif.org/ver10/device/wsdl",
      "events_service": "http://www.onvif.org/ver10/events/wsdl"}


def namespace_available() -> bool:
    if not shutil.which("unshare"):
        return False
    r = subprocess.run(["unshare", "-rmn", "sh", "-c", "mount -t tmpfs none /run && mount -t tmpfs none /var"],
                       capture_output=True)
    return r.returncode == 0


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


def config(path: Path, events_total: int) -> Path:
    conf = json.loads((ROOT / "res" / "onvif.json").read_text())
    conf.setdefault("server", {}).update({"username": USER, "password": PASS, "log_level": "FATAL"})
    events = conf.setdefault("events", [])
    for i in range(events_total - len(events)):
        events.append({"topic": EXTRA_TOPIC, "input_file": f"/run/motion/input_{i}",
                       "sources": [{"name": "InputToken", "type": "tt:ReferenceToken", "value": f"DI_{i}"}]})
    assert len(conf.get("relays", [])) == 2, "res/onvif.json is expected to have two relays"
    path.write_text(json.dumps(conf))
    return path


class RelayEventLimitTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.conf_one_short = config(Path(cls.tmp.name) / "onvif-short.json", MAX_EVENTS - 1)
        cls.conf_full = config(Path(cls.tmp.name) / "onvif-full.json", MAX_EVENTS)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_cgi(self, conf, service, op):
        body = ('<?xml version="1.0" encoding="UTF-8"?><s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope">'
                f'<s:Header>{wsse()}</s:Header><s:Body><{op} xmlns="{NS[service]}"/></s:Body></s:Envelope>').encode()
        env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "REQUEST_METHOD": "POST",
               "CONTENT_LENGTH": str(len(body)), "CONTENT_TYPE": "application/soap+xml",
               "SCRIPT_NAME": f"/onvif/{service}", "REQUEST_URI": f"/onvif/{service}"}
        for k in ("ASAN_OPTIONS", "UBSAN_OPTIONS"):
            if k in os.environ:
                env[k] = os.environ[k]
        r = subprocess.run([str(SERVER), "-c", str(conf), service], input=body, env=env,
                           cwd=ROOT / "res", capture_output=True, timeout=20)
        out, err = r.stdout.decode(errors="replace"), r.stderr.decode(errors="replace")
        self.assertGreaterEqual(r.returncode, 0, f"died on signal {-r.returncode}: {err[-800:]}")
        for report in ("runtime error:", "ERROR: AddressSanitizer"):
            self.assertNotIn(report, err, err[-1500:])
        self.assertIn(f"{op}Response", out, f"no answer (exit {r.returncode}): {err[-600:]}")
        return out

    @unittest.skipUnless(SERVER.exists(), f"build the server first ({SERVER} not found)")
    @unittest.skipIf(any(os.path.exists(p) for p in STREAMER_CONFIGS), "a streamer config on this host sets the login")
    def test_one_relay_event_fits(self):
        self.run_cgi(self.conf_one_short, "device_service", "GetSystemDateAndTime")
        relays = self.run_cgi(self.conf_one_short, "device_service", "GetRelayOutputs")
        self.assertEqual(len(re.findall(r"<tds:RelayOutputs token=", relays)), 2, relays[-600:])
        props = self.run_cgi(self.conf_one_short, "events_service", "GetEventProperties")
        self.assertIn("DigitalInput", props)
        self.assertEqual(props.count("<tns1:Relay "), 1, "the one relay event that fits is listed")

    @unittest.skipUnless(SERVER.exists(), f"build the server first ({SERVER} not found)")
    @unittest.skipIf(any(os.path.exists(p) for p in STREAMER_CONFIGS), "a streamer config on this host sets the login")
    def test_full_events_leave_no_room_for_relay_events(self):
        self.run_cgi(self.conf_full, "device_service", "GetSystemDateAndTime")
        props = self.run_cgi(self.conf_full, "events_service", "GetEventProperties")
        self.assertIn("DigitalInput", props)
        self.assertEqual(props.count("<tns1:Relay "), 0)

    @unittest.skipUnless(NOTIFY.exists(), f"build the notify server first ({NOTIFY} not found)")
    @unittest.skipUnless(namespace_available(), "unshare cannot make a user and mount namespace here")
    def test_notify_server_starts(self):
        script = f'''
mount -t tmpfs none /run && mount -t tmpfs none /var && mount -t tmpfs none /dev/shm || exit 77
mkdir -p /run/motion /var/www/onvif && ln -s "{ROOT}/res/notify_files" /var/www/onvif/notify_files
"{NOTIFY}" -c "{self.conf_one_short}" -p "{self.tmp.name}/notify.pid" & pid=$!
i=0; while [ ! -s "{self.tmp.name}/notify.pid" ] && kill -0 $pid 2>/dev/null && [ $i -lt 100 ]; do sleep 0.1; i=$((i+1)); done
sleep 1
if kill -0 $pid 2>/dev/null; then kill $pid; wait $pid; exit 0; fi
wait $pid; echo "notify server exited with $?" >&2; exit 1
'''
        env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin")}
        for k in ("ASAN_OPTIONS", "UBSAN_OPTIONS"):
            if k in os.environ:
                env[k] = os.environ[k]
        r = subprocess.run(["unshare", "-rmn", "sh", "-c", script], env=env, capture_output=True, timeout=30)
        err = r.stderr.decode(errors="replace")
        if r.returncode == 77:
            self.skipTest("the namespace's tmpfs mounts failed")
        self.assertEqual(r.returncode, 0, err[-1500:])
        for report in ("runtime error:", "ERROR: AddressSanitizer"):
            self.assertNotIn(report, err, err[-1500:])


if __name__ == "__main__":
    unittest.main()
