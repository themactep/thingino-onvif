#!/usr/bin/env python3
"""A username without a password fails authentication instead of crashing.

The server takes its login from the streamer's config, or else from the
server section of onvif.json; either can give a username and no password.
Each case runs the built onvif_simple_server once as a CGI (the request body
on stdin, the HTTP headers in the environment) with res/onvif.json, a username
and no password, and checks that the process exits normally: a request with a
WS-Security UsernameToken is refused with 401, a PRE_AUTH one is answered.
Build the server first (make, or make debug for AddressSanitizer); set
ONVIF_SERVER to its path when it is not at the top of the tree. The host must
have no streamer config (/run/prudynt.json, /etc/prudynt.json,
/etc/streamer.d/rtsp.json, /etc/timps.conf, /etc/raptor.conf), whose login
would take the place of the one set here; the cases are skipped when it does.
"""

from __future__ import annotations

import base64
import datetime
import hashlib
import json
import os
import re
import secrets
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SERVER = Path(os.environ.get("ONVIF_SERVER", ROOT / "onvif_simple_server"))
STREAMER_CONFIGS = ["/run/prudynt.json", "/etc/prudynt.json", "/etc/streamer.d/rtsp.json", "/etc/timps.conf", "/etc/raptor.conf"]
USER = "tester"
DEVICE_NS = "http://www.onvif.org/ver10/device/wsdl"


def wsse(password):
    nonce = secrets.token_bytes(16)
    created = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    digest = base64.b64encode(hashlib.sha1(nonce + created.encode() + password.encode()).digest()).decode()
    return ('<wsse:Security xmlns:wsse="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-secext-1.0.xsd" '
            'xmlns:wsu="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-utility-1.0.xsd"><wsse:UsernameToken>'
            f'<wsse:Username>{USER}</wsse:Username><wsse:Password Type="http://docs.oasis-open.org/wss/2004/01/'
            f'oasis-200401-wss-username-token-profile-1.0#PasswordDigest">{digest}</wsse:Password>'
            f'<wsse:Nonce>{base64.b64encode(nonce).decode()}</wsse:Nonce><wsu:Created>{created}</wsu:Created>'
            '</wsse:UsernameToken></wsse:Security>')


def envelope(op, header=""):
    return ('<?xml version="1.0" encoding="UTF-8"?><s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope">'
            f'<s:Header>{header}</s:Header><s:Body><{op} xmlns="{DEVICE_NS}"/></s:Body></s:Envelope>')


@unittest.skipUnless(SERVER.exists(), f"build the server first ({SERVER} not found)")
@unittest.skipIf(any(os.path.exists(p) for p in STREAMER_CONFIGS), "a streamer config on this host sets the login")
class AuthWithoutPasswordTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        conf = json.loads((ROOT / "res" / "onvif.json").read_text())
        server = conf.setdefault("server", {})
        server.update({"username": USER, "log_level": "FATAL"})
        server.pop("password", None)
        conf.pop("password", None)
        cls.conf = Path(cls.tmp.name) / "onvif.json"
        cls.conf.write_text(json.dumps(conf))

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_cgi(self, body):
        env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "REQUEST_METHOD": "POST",
               "CONTENT_LENGTH": str(len(body)), "CONTENT_TYPE": "application/soap+xml",
               "SCRIPT_NAME": "/onvif/device_service", "REQUEST_URI": "/onvif/device_service"}
        for k in ("ASAN_OPTIONS", "UBSAN_OPTIONS"):
            if k in os.environ:
                env[k] = os.environ[k]
        r = subprocess.run([str(SERVER), "-c", str(self.conf), "device_service"], input=body.encode(), env=env,
                           cwd=ROOT / "res", capture_output=True, timeout=20)
        out, err = r.stdout.decode(errors="replace"), r.stderr.decode(errors="replace")
        self.assertGreaterEqual(r.returncode, 0, f"died on signal {-r.returncode}: {err[-800:]}")
        for report in ("runtime error:", "ERROR: AddressSanitizer"):
            self.assertNotIn(report, err, err[-1500:])
        head, _, rest = out.partition("\r\n\r\n")
        status = int(re.search(r"^Status: (\d+)", head, re.M).group(1)) if "Status:" in head else 200
        return status, rest

    def test_a_username_token_is_refused(self):
        for password in ("", "anything"):
            with self.subTest(password=password):
                status, body = self.run_cgi(envelope("GetDeviceInformation", wsse(password)))
                self.assertEqual(status, 401, body[-300:])

    def test_a_request_without_credentials_is_refused(self):
        status, body = self.run_cgi(envelope("GetDeviceInformation"))
        self.assertEqual(status, 401, body[-300:])

    def test_pre_auth_answers_with_or_without_a_token(self):
        for header in ("", wsse("anything")):
            with self.subTest(token=bool(header)):
                status, body = self.run_cgi(envelope("GetSystemDateAndTime", header))
                self.assertEqual(status, 200, body[-300:])
                self.assertIn("GetSystemDateAndTimeResponse", body)


if __name__ == "__main__":
    unittest.main()
