#!/usr/bin/env python3
"""With one media profile, Media2 calls do not read a second one.

The profiles array holds exactly profiles_num entries. Each case runs the
built onvif_simple_server once as a CGI (the request body on stdin, the HTTP
headers in the environment) with res/onvif.json cut to its first profile and
Media2 on, and checks that the process exits normally: a token naming the
missing second profile, or no profile at all, gets a fault, and the first
profile's token an answer. A read past the array does not always crash a
production build; an AddressSanitizer build (make debug) reports it every
time. Build the server first; set ONVIF_SERVER to its path when it is not at
the top of the tree. The host must have no streamer config (/run/prudynt.json,
/etc/prudynt.json, /etc/streamer.d/rtsp.json, /etc/timps.conf,
/etc/raptor.conf), whose login would take the place of the one set here; the
cases are skipped when it does.
"""

from __future__ import annotations

import base64
import datetime
import hashlib
import json
import os
import secrets
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SERVER = Path(os.environ.get("ONVIF_SERVER", ROOT / "onvif_simple_server"))
STREAMER_CONFIGS = ["/run/prudynt.json", "/etc/prudynt.json", "/etc/streamer.d/rtsp.json", "/etc/timps.conf", "/etc/raptor.conf"]
USER, PASS = "tester", secrets.token_hex(8)
MEDIA2_NS = "http://www.onvif.org/ver20/media/wsdl"
CALLS = {
    "GetVideoSourceConfigurations": "GetVideoSourceConfigurationsResponse",
    "GetVideoSourceConfigurationOptions": "GetVideoSourceConfigurationOptionsResponse",
    "GetAudioSourceConfigurations": "GetAudioSourceConfigurationsResponse",
    "GetAudioOutputConfigurations": "GetAudioOutputConfigurationsResponse",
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


def envelope(op, token):
    return ('<?xml version="1.0" encoding="UTF-8"?><s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope">'
            f'<s:Header>{wsse()}</s:Header><s:Body><{op} xmlns="{MEDIA2_NS}"><ProfileToken>{token}</ProfileToken>'
            f'</{op}></s:Body></s:Envelope>')


@unittest.skipUnless(SERVER.exists(), f"build the server first ({SERVER} not found)")
@unittest.skipIf(any(os.path.exists(p) for p in STREAMER_CONFIGS), "a streamer config on this host sets the login")
class SingleProfileTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        conf = json.loads((ROOT / "res" / "onvif.json").read_text())
        conf.setdefault("server", {}).update({"username": USER, "password": PASS, "log_level": "FATAL"})
        conf["adv_enable_media2"] = True
        first = next(iter(conf["profiles"]))
        conf["profiles"] = {first: conf["profiles"][first]}
        cls.first = conf["profiles"][first]["name"]
        cls.conf = Path(cls.tmp.name) / "onvif.json"
        cls.conf.write_text(json.dumps(conf))

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_cgi(self, op, token):
        body = envelope(op, token).encode()
        env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "REQUEST_METHOD": "POST",
               "CONTENT_LENGTH": str(len(body)), "CONTENT_TYPE": "application/soap+xml",
               "SCRIPT_NAME": "/onvif/media2_service", "REQUEST_URI": "/onvif/media2_service"}
        for k in ("ASAN_OPTIONS", "UBSAN_OPTIONS"):
            if k in os.environ:
                env[k] = os.environ[k]
        r = subprocess.run([str(SERVER), "-c", str(self.conf), "media2_service"], input=body, env=env,
                           cwd=ROOT / "res", capture_output=True, timeout=20)
        out, err = r.stdout.decode(errors="replace"), r.stderr.decode(errors="replace")
        self.assertGreaterEqual(r.returncode, 0, f"{op} died on signal {-r.returncode}: {err[-800:]}")
        for report in ("runtime error:", "ERROR: AddressSanitizer"):
            self.assertNotIn(report, err, err[-1500:])
        return out

    def test_second_or_unknown_profile_token_gets_a_fault(self):
        for op in CALLS:
            for token in ("Profile_1", "NoSuchProfile"):
                with self.subTest(op=op, token=token):
                    self.assertIn("Fault", self.run_cgi(op, token))

    def test_first_profile_token_is_answered(self):
        for op, response in CALLS.items():
            with self.subTest(op=op):
                self.assertIn(response, self.run_cgi(op, self.first))


if __name__ == "__main__":
    unittest.main()
