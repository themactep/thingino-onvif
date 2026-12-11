#!/usr/bin/env python3
"""Subscribe refuses an https callback address.

onvif_notify_server has no TLS client: for an https:// consumer reference it
connects to port 443 and sends plain HTTP, so the client never receives a
notification and sees no error. Subscribe now answers such an address with
ter:InvalidArgVal. The case starts the built notify server in a user, mount
and network namespace (tmpfs over /run, /var and /dev/shm, the templates
linked from res/, loopback up as the interface the answers name), which
provides the subscriptions' shared memory, and runs onvif_simple_server as a
CGI there with res/onvif.json and a login: Subscribe with an https address
(either case of the scheme) gets the fault, with an http address a
SubscribeResponse. It is skipped where unshare cannot make the namespace.
Build the servers first (make, or make debug for AddressSanitizer); set
ONVIF_SERVER and ONVIF_NOTIFY_SERVER to their paths when they are not at the
top of the tree. The host must have no streamer config (/run/prudynt.json,
/etc/prudynt.json, /etc/streamer.d/rtsp.json, /etc/timps.conf,
/etc/raptor.conf), whose login would take the place of the one set here; the
case is skipped when it does.
"""

from __future__ import annotations

import base64
import datetime
import hashlib
import json
import os
import secrets
import shutil
import subprocess
import tempfile
import unittest
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SERVER = Path(os.environ.get("ONVIF_SERVER", ROOT / "onvif_simple_server"))
NOTIFY = Path(os.environ.get("ONVIF_NOTIFY_SERVER", ROOT / "onvif_notify_server"))
USER, PASS = "tester", secrets.token_hex(8)
STREAMER_CONFIGS = ["/run/prudynt.json", "/etc/prudynt.json", "/etc/streamer.d/rtsp.json", "/etc/timps.conf", "/etc/raptor.conf"]
ADDRESSES = {"https": "https://192.0.2.10/onvif/notify", "HTTPS": "HTTPS://192.0.2.10:8443/onvif/notify",
             "https-no-slash": "https:192.0.2.10/onvif/notify",
             "http": "http://192.0.2.10/onvif/notify"}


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


def subscribe(address: str) -> bytes:
    return ('<?xml version="1.0" encoding="UTF-8"?><s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope" '
            'xmlns:wsa="http://www.w3.org/2005/08/addressing" xmlns:wsnt="http://docs.oasis-open.org/wsn/b-2">'
            f'<s:Header>{wsse()}<wsa:Action>http://docs.oasis-open.org/wsn/bw-2/NotificationProducer/SubscribeRequest</wsa:Action>'
            f'<wsa:MessageID>urn:uuid:{uuid.uuid4()}</wsa:MessageID>'
            '</s:Header><s:Body><wsnt:Subscribe><wsnt:ConsumerReference>'
            f'<wsa:Address>{address}</wsa:Address></wsnt:ConsumerReference>'
            '<wsnt:InitialTerminationTime>PT60S</wsnt:InitialTerminationTime></wsnt:Subscribe></s:Body></s:Envelope>').encode()


@unittest.skipUnless(SERVER.exists() and NOTIFY.exists(), f"build the servers first ({SERVER}, {NOTIFY})")
@unittest.skipUnless(namespace_available(), "unshare cannot make a user and mount namespace here")
@unittest.skipIf(any(os.path.exists(p) for p in STREAMER_CONFIGS), "a streamer config on this host sets the login")
class HttpsCallbackTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        conf = json.loads((ROOT / "res" / "onvif.json").read_text())
        server = conf.setdefault("server", {})
        server.update({"username": USER, "password": PASS, "log_level": "FATAL"})
        server["ifs"] = "lo"
        conf["events_enable"] = 3
        (d / "onvif.json").write_text(json.dumps(conf))
        for name, address in ADDRESSES.items():
            (d / f"{name}.xml").write_bytes(subscribe(address))
        cgi = "\n".join(
            f'CONTENT_LENGTH=$(wc -c < "{d}/{name}.xml") "{SERVER}" -c "{d}/onvif.json" events_service '
            f'< "{d}/{name}.xml" > "{d}/{name}.out" 2> "{d}/{name}.err"; echo $? > "{d}/{name}.rc"'
            for name in ADDRESSES)
        script = f'''
mount -t tmpfs none /run && mount -t tmpfs none /var && mount -t tmpfs none /dev/shm || exit 77
ip link set lo up 2>/dev/null
mkdir -p /run/motion /var/www/onvif && ln -s "{ROOT}/res/notify_files" /var/www/onvif/notify_files
"{NOTIFY}" -c "{d}/onvif.json" -p "{d}/notify.pid" & pid=$!
i=0; while [ ! -s "{d}/notify.pid" ] && kill -0 $pid 2>/dev/null && [ $i -lt 100 ]; do sleep 0.1; i=$((i+1)); done
sleep 1
kill -0 $pid 2>/dev/null || {{ echo "the notify server did not start" >&2; exit 1; }}
export REQUEST_METHOD=POST CONTENT_TYPE=application/soap+xml SCRIPT_NAME=/onvif/events_service REQUEST_URI=/onvif/events_service
cd "{ROOT}/res"
{cgi}
kill $pid; wait $pid
exit 0
'''
        env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin")}
        for k in ("ASAN_OPTIONS", "UBSAN_OPTIONS"):
            if k in os.environ:
                env[k] = os.environ[k]
        cls.result = subprocess.run(["unshare", "-rmn", "sh", "-c", script], env=env, capture_output=True, timeout=60)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def answer(self, name):
        if self.result.returncode == 77:
            self.skipTest("the namespace's tmpfs mounts failed")
        self.assertEqual(self.result.returncode, 0, self.result.stderr.decode(errors="replace")[-1500:])
        d = Path(self.tmp.name)
        out = (d / f"{name}.out").read_text(errors="replace")
        err = (d / f"{name}.err").read_text(errors="replace")
        self.assertEqual((d / f"{name}.rc").read_text().strip(), "0", err[-800:])
        for report in ("runtime error:", "ERROR: AddressSanitizer"):
            self.assertNotIn(report, err, err[-1500:])
        return out

    def test_https_address_is_refused(self):
        for name in ("https", "HTTPS", "https-no-slash"):
            with self.subTest(address=ADDRESSES[name]):
                out = self.answer(name)
                self.assertNotIn("SubscribeResponse", out)
                self.assertIn("InvalidArgVal", out, out[-600:])

    def test_http_address_is_subscribed(self):
        out = self.answer("http")
        self.assertIn("SubscribeResponse", out, out[-600:])


if __name__ == "__main__":
    unittest.main()
